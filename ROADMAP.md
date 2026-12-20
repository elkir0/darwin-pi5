# Roadmap

<!-- SPDX-License-Identifier: MIT -->

As of 2026-12-20. Where it stands: [`README.md`](README.md) and [`STATUS.md`](STATUS.md). What this plan is built
from (Apple's applications tried on the board, every branch of Project Malum and Pectin's recent work, the small
faults left open): [the note of 2026-12-20](docs/research/2026-12-20-applications-malum-pectin.md). The plan of
2026-12-15, kept as a record, is at the end.

The order is the one a user meets the gaps in. A size is S (under a day), M (days) or L (weeks). Each step is done
when it is measured on the board and written in [`HIL_JOURNAL.md`](HIL_JOURNAL.md).

## Where the desktop is

On a Raspberry Pi 5 (4 GB), from a USB SSD: the macOS 27.2.1 desktop in 4 to 5 minutes, drawn by the GPU; a moved
window at about 40 images a second; 85 to 95 % of the processor idle at rest; Chess in 3D at 3 to 4 images a second.
Photos, Calculator, TextEdit, Freeform, System Settings and Activity Monitor open in 8 to 12 s and draw right.
Maps draws through our Metal device, without maps. What does not work yet is below.

## 1. The web (first)

Nothing that shows a web page works today, Safari or not.

| Step | Why | Size |
|---|---|---|
| A 47-bit user address space | WebKit's content process stops in `Gigacage::ensureGigacage()`: a process has 39 bits here, and the largest range it can reserve is 32 GiB. The board's pmaps use a sub-page L1 table (T0SZ 25) where Apple's virtual Mac uses T0SZ 17 | M to L |
| Install the App cryptex | Safari lives there, and the recipe does not install it (Pectin does, `639afea`) | M |
| A null audio output | videos with sound do not play without an output device; Malum's is written against the public API only | M |
| Then measure Safari | against the same page on a Mac: JavaScript, canvas, WebGL, scrolling | S |

## 2. The screen

| Step | Why | Size |
|---|---|---|
| The monitor's own modes, from its EDID | we announce one mode, 1280x800 at 60 Hz; Malum reads the monitor's, Pectin reports 1440p at 144 Hz | M |
| Underscan | for televisions that overscan | S to M |
| Show each frame by a flip of the HVS, not a copy | each frame is copied to the screen by the TFU, 5.3 to 5.6 ms; Pectin keeps two buffers and flips at the next frame, then lets Metal draw straight into the hidden one (`drivers/display/display_bcm2712.cpp`, `direct_acquire`, `direct_finish`). No tearing; a gain in images a second is not certain | M |
| The cursor plane without the race (Q184) | today it is off by default; then the cursor by the HVS, after the flip, as Pectin does (`drivers/display/cursor.hpp`, `hvs_plane.hpp`) | M, then L |

## 3. Speed

| Step | Why | Size |
|---|---|---|
| Measure the processor's clock (first) | nothing of ours asks the firmware for a clock rate, and our `config.txt` says nothing of one. Pectin reads that the firmware's turbo lasts 60 s and that the system must then ask for more than the minimum (1,500 to 2,400 MHz): our cores may run at 1.5 GHz. Read the ARM clock (id 3, `GET_CLOCK_RATE` and `GET_CLOCK_MEASURED`) every 10 s for two minutes. If it is 1,500 MHz: ask for the maximum, watching the temperature, the voltage and the V3D's clock, which can move with it; then a governor (Pectin's `drivers/power/cpu_dvfs_governor.hpp`). At best 1.6 times what the processor limits; nothing if it already runs at 2,400 | S, then M |
| Measure where a Chess frame goes | 77 ms an image, 61 of them on the GPU: what the GPU does in them | S |
| The 10 ms copy out of each frame | a third of the moved window's frame cost | M |
| The kernel's submission without waiting | the plug-in already commits from its own thread; the kernel waits for each job | L |
| First-draw compiles | a cold boot spends tens of seconds compiling shaders the disk cache does not hold yet | M |

## 4. Applications that fail in small ways

| Step | Why | Size |
|---|---|---|
| OpenGL | Grapher's window is on screen and empty | M |
| Preview's white rectangle | one tile of a HEIC picture is not drawn | S to find |
| QuickTime Player's missing window | its open panel is not shown | S to find |
| Metal features apps ask for | MSAA 4x, heaps, `Depth24Stencil8`, ASTC, swizzled views, then argument buffers | M each |
| Compute without faults | compute jobs still fault (`dtvgpu_csd=1`), so they are off by default | M |

## 5. The board's devices

| Step | Why | Size |
|---|---|---|
| Join a real Wi-Fi network | tested only against a fake card | S |
| A real NVMe disk on the board | used under QEMU only; first the core's lost wake-up seen in the tests on GitHub's Mac runner; then PCIe Gen 3 and one mapping a request, as Pectin did | S to M |
| A FAT or exFAT key | `diskutil` offers both; never tried | S |
| Sound on HDMI | there is none; Pectin has it in part (`drivers/audio/`: the HDMI audio block, a DMA ring, an `IOAudioDevice`), and says the device is sometimes missing after a start. Malum took its own out | M |
| Apple's own USB stack on RP1 | every class of device at once, as Malum and Pectin run it | L |
| The macOS Wi-Fi menu, then Bluetooth | today a root tool, and no Bluetooth | L each |
| Small properties | `IOPrimaryInterface` on `en0`, the production status, the kinds of the cores and the memory's maker for System Information | S to M |

## 6. The kernel

| Step | Why | Size |
|---|---|---|
| Count the traps | `dtvtrap=1` counts by class; no total was ever written down | S |
| corecrypto's PAC words | they trap at each execution, as its self-test must see Apple's bytes; Malum rewrites them when the self-test does not run, and reports boot traps from about 59 million to 1.7 million. A security decision first | M |
| Hold the desktop for hours | every driver on, and look at what crashes in a loop | M |

## 7. Installing it

| Step | Why | Size |
|---|---|---|
| The image made end to end by the recipe | parts are still done by hand | M |
| An installer | from your own restore image to a disk, in one command, as Malum and Pectin have | L |

## The small faults

Each one, with what is known of its cause, is in section 3 of
[the note](docs/research/2026-12-20-applications-malum-pectin.md). None of them stops the desktop.

## Not planned

- Apple ID, iCloud, the App Store, Apple's activation servers: nothing of darwin-pi5 talks to them, and the network
  guard keeps it so.
- Distributing anything of Apple's.
- Removing a protection without its row in [`docs/security-debt.md`](docs/security-debt.md).

## The plan of 2026-12-15 (record)

The macOS 13.5 route on `xnu-8796.141.3` was frozen at its QEMU state (ADR 0022, tag `macos-13.5-frozen`). The
platform's milestones M0 to M6 (loader, console, interrupts, card, GPU through Mesa, four cores) were done by
2026-12-08, and the gates G3a to G3g of the board's other devices have since been passed or replaced by the drivers
of [`kexts/`](kexts/). The macOS 27.2.1 route on `xnu-12377.121.6` reached the desktop on the board on 2026-12-18.
The full text is in the history of this file.
