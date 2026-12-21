# Roadmap

<!-- SPDX-License-Identifier: MIT -->

As of 2026-12-20, night. Where it stands: [`README.md`](README.md) and [`STATUS.md`](STATUS.md). What this plan is built
from (Apple's applications tried on the board, every branch of Project Malum and Pectin's recent work, the small
faults left open): [the note of 2026-12-20](docs/research/2026-12-20-applications-malum-pectin.md). The plan of
2026-12-15, kept as a record, is at the end.

The order is the one a user meets the gaps in. A size is S (under a day), M (days) or L (weeks). Each step is done
when it is measured on the board and written in [`HIL_JOURNAL.md`](HIL_JOURNAL.md).

## Where the desktop is

On a Raspberry Pi 5 (4 GB), from a USB SSD: the macOS 27.2.1 desktop in 4 to 5 minutes (216 s in `m27-hw-67`), drawn
by the GPU; the cores scale from 1,500 to 2,400 MHz under load (`dtvclock=3`); a moved window at 45.0 to 48.8 images
a second (`m27-hw-69`); 85 to 95 % of the processor idle at rest; Chess in 3D at 213 to 214 images in 40 s (44 ms an
image, `m27-hw-66`, `m27-hw-69`). Photos, Calculator, TextEdit, Freeform, System Settings and Activity Monitor open
in 8 to 12 s and draw right; Maps draws through our Metal device, without maps. Safari opens from the App cryptex in
19.5 s (`m27-hw-67`), a web page's canvas 2D draws at 60.1 images a second (`m27-hw-68`), and CoreAudio has a null
output device (`DtvNullAudio`). JavaScript's floats and sort take about 250 ms with patch 0197 (`dtvpacjit=1`), its
integers 6.7 s (FJCVTZS emulated); WebGL draws nothing, and the V3D
still runs at 500 of its 1,150 MHz. What does not work yet is below.

## 1. The web (first)

Safari opens and a web page's canvas 2D draws at 60 images a second (`m27-hw-67`, `m27-hw-68`, `m27-hw-73`); JavaScript's
integers are slow (FJCVTZS emulated) and WebGL draws nothing.

| Step | Why | Size |
|---|---|---|
| A 47-bit user address space | **Done** (patch 0195, `m27-hw-67`, and patch 0196 for FRINT32Z in `m27-hw-68`). T0SZ and T1SZ 17 give processes `0x7ffffe000000` (131,067 GiB) and 1,024 GiB in one range (32 GiB before), past `Gigacage::ensureGigacage()`; 376,079 FRINTTS emulated with no SIGILL | Done |
| Install the App cryptex | **Done** (`tools/cryptex`, `m27-hw-67`, `m27-hw-68`). `Cryptex1,AppOS` laid out under `/System/Volumes/Preboot/Cryptexes/App` (3,254 entries, Safari's signature valid); Safari opens in 19.5 s | Done |
| A null audio output | **Done** (`DtvNullAudio`, `tools/audio/null`, `m27-hw-67`). "Raspberry Pi Null Audio" (2 channels, 48,000 Hz, Virtual), default output device; `afplay` of a 1.49 s sound returns in 3.15 s | Done |
| Then measure Safari | Measured in Safari itself (`m27-hw-73`, `dtvpacjit=1`): integers 6,736 ms, floats 253, sort 242, JSON 80, DOM 203, an idle page 60.6 images a second, canvas 2D 59.9; WebGL draws no frame. Scrolling and CSS wait for WebGL's test, which never ends | S |
| JavaScript: FJCVTZS in the JIT's code | The JIT is on; its signed calls and returns trapped until patch 0197 rewrote them in place (`dtvpacjit=1`, `m27-hw-73`: floats 2,695 → 259 ms, sort 3,770 → 234). The integer test stays at 6.9 s: 30 million FJCVTZS, each emulated at about 230 ns, and FJCVTZS has no one-word equivalent on this core (it wraps modulo 2^32 and sets Z) | M |
| WebGL and Grapher: shaders compiled from source at run time (`newLibraryWithSource:`), not traced | WebGL returns a context and draws no frame in 460 s (`m27-hw-68`, `m27-hw-69`), and Grapher's OpenGL window stays empty (`m27-hw-62`). WebGL goes through ANGLE, which compiles shaders from source at run time; our translator takes Apple's compiled AIR only (inferred, not traced) | M |

## 2. The screen

| Step | Why | Size |
|---|---|---|
| The monitor's own modes, from its EDID | we announce one mode, 1280x800 at 60 Hz; Malum reads the monitor's, Pectin reports 1440p at 144 Hz | M |
| Underscan | for televisions that overscan | S to M |
| Each frame by a flip of the HVS | **The flip is proved** (`DtvHvs`, `dtvhvs=2`, `m27-hw-75`): a list built as Pectin builds its own, at 0x600, taken by the HVS, then the firmware's again. Next: two buffers WindowServer's frames go to and a list armed per frame in `DtvMobileFramebuffer`, then drawing straight into the hidden buffer; the TFU's copy is 8.4 to 9.8 ms a frame today | M |
| The cursor plane without the race (Q184) | today it is off by default; then the cursor by the HVS, after the flip, as Pectin does (`drivers/display/cursor.hpp`, `hvs_plane.hpp`) | M, then L |

## 3. Speed

| Step | Why | Size |
|---|---|---|
| The processor's clock and its governor | **Done** (`DtvClock`, `dtvclock=1|2|3`, `m27-hw-65`, `m27-hw-66`, `m27-hw-69`). The cores ran at the firmware's minimum, 1,500 MHz; now 2,400 MHz under load with a 10-level governor and an 80 °C guard (at most 68.0 °C under 90 s on four cores, throttled word 0). Moved window 37.3–39.6 to 45.0–48.8 images a second; Chess 132 to 213–214 images in 40 s (78 to 44 ms an image) | Done |
| The V3D's clock: 500 of 1,150 MHz | Clock 5 (V3D) runs at its minimum, 500 MHz, and does not move when ARM is raised to 2,400 MHz; the firmware announces 1,150 MHz as its maximum (`m27-hw-65`, `m27-hw-66`). Raising the GPU clock is the author's decision | S, the author's decision |
| Measure where a Chess frame goes | 44 ms an image, 32 of them on the GPU (`m27-hw-66`): what the GPU does in them | S |
| The 10 ms copy out of each frame | a third of the moved window's frame cost | M |
| The kernel's submission without waiting | the plug-in already commits from its own thread; the kernel waits for each job | L |
| First-draw compiles | a cold boot spends tens of seconds compiling shaders the disk cache does not hold yet | M |

## 4. Applications that fail in small ways

| Step | Why | Size |
|---|---|---|
| OpenGL | Grapher's window is on screen and empty; shares the runtime-compiled shader question (`newLibraryWithSource:`) in section 1 | M |
| Preview's white rectangle | one tile of a HEIC picture is not drawn | S to find |
| QuickTime Player's missing window | its open panel is not shown | S to find |
| Metal features apps ask for | MSAA 4x, heaps, `Depth24Stencil8`, ASTC, swizzled views, then argument buffers | M each |
| Compute without faults | compute jobs still fault (`dtvgpu_csd=1`), so they are off by default | M |

## 5. The board's devices

| Step | Why | Size |
|---|---|---|
| Join a real Wi-Fi network | tested only against a fake card | S |
| A real NVMe disk on the board | used under QEMU only; the lost wake-up seen on GitHub's Mac runner is **done** (it was the test's fake in `tests/nvme_host.c`, guarded by `test_wakeup_window`); remaining: a real disk on the board, then PCIe Gen 3 and one mapping a request, as Pectin did | S to M |
| A FAT or exFAT key | `diskutil` offers both; never tried | S |
| Sound on HDMI | there is none; Pectin has it in part (`drivers/audio/`: the HDMI audio block, a DMA ring, an `IOAudioDevice`), and says the device is sometimes missing after a start. Malum took its own out | M |
| Apple's own USB stack on RP1 | every class of device at once, as Malum and Pectin run it | L |
| The macOS Wi-Fi menu, then Bluetooth | today a root tool, and no Bluetooth | L each |
| Small properties | **Done** (`DtvSysInfo` and `IOPrimaryInterface`, `m27-hw-65`, `m27-hw-66`). `IOPrimaryInterface` reads Yes on `en0`; `DtvSysInfo` (`dtvsysinfo=1`) publishes `effective-production-status-ap`, the memory's maker (Micron, JEDEC `0xff`), the firmware's version, and `cluster-type` / `p-core-count` on the live registry (`cluster-type` does not change System Information, which reads `hw.perflevel0.name`) | Done |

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
Done since that note:

- **The translator's four small faults** (`tools/gpu/air`, `tests/test_air_malum.py`, `m27-hw-68`): `[[front_facing]]` as 8-bit (`b2i8`), a local pointer array mixing device and threadgroup memory (refused), clearing all eight colour targets (only bound targets cleared), and 64-bit `mad_sat` (256 of 256 exact each signed and unsigned on the V3D).
- **The NVMe test's lost wake-up** (`tests/nvme_host.c`): the fake read the core's counters without the core's lock (`test_wakeup_window` guards it).
- **The guest's script loop stopping after 241 scripts** (`m27-hw-64`, bench tools outside the repository): `dtv-update.sh`'s 1,200 s timeout killed `run.sh`; now its own launchd job (`com.darwintv.gloop`, 300 of 300 scripts in 11 min, still alive at 22.9 min).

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
