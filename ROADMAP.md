# Roadmap

<!-- SPDX-License-Identifier: MIT -->

As of 2026-12-22, morning. Where it stands: [`README.md`](README.md) and [`STATUS.md`](STATUS.md). What this plan is built
from (Apple's applications tried on the board, every branch of Project Malum and Pectin's recent work, the small
faults left open): [the note of 2026-12-20](docs/research/2026-12-20-applications-malum-pectin.md). The plan of
2026-12-15, kept as a record, is at the end.

The order is the one a user meets the gaps in. A size is S (under a day), M (days) or L (weeks). Each step is done
when it is measured on the board and written in [`HIL_JOURNAL.md`](HIL_JOURNAL.md).

## Where the desktop is

On a Raspberry Pi 5 (4 GB), from a USB SSD: the macOS 27.2.1 desktop in 4 to 5 minutes (216 s in `m27-hw-67`), drawn
by the GPU; the cores scale from 1,500 to 2,400 MHz under load (`dtvclock=3`); a moved window at 49 to 55 images a
second on a fresh desktop, 26 to 30 with several glass windows open (`m27-hw-122`); 85 to 95 % of the processor idle at
rest; Chess in 3D at 237 to 251 images in 40 s (`m27-hw-120`, `m27-hw-122`). Photos, Calculator, TextEdit, Freeform, System Settings and Activity Monitor open
in 8 to 12 s and draw right; Maps draws through our Metal device, without maps. Safari opens from the App cryptex in
19.5 s (`m27-hw-67`), a web page's canvas 2D draws at 60.1 images a second (`m27-hw-68`), and CoreAudio has a null
output device (`DtvNullAudio`). JavaScript's floats and sort take about 250 ms with patch 0197 (`dtvpacjit=1`), its
integers 3,357 ms with patch 0200 (`dtvjscvt_fast=1`, `m27-hw-92`); WebGL draws in Safari, no program being named any
more (`dtvmetal_auto=31`, 58.9 images a second in `m27-hw-122`), and the V3D runs at its maximum, 1,150 MHz, while it works, whatever the firmware reports. What does not work yet is below.

## 1. The web (first)

Safari opens and a web page's canvas 2D draws at 60 images a second (`m27-hw-67`, `m27-hw-68`, `m27-hw-73`); JavaScript's
integers are slow (3,357 ms with `dtvjscvt_fast=1`, `m27-hw-92`) and WebGL draws in Safari with `dtvmetal_mac2=` (`m27-hw-90`).

| Step | Why | Size |
|---|---|---|
| A 47-bit user address space | **Done** (patch 0195, `m27-hw-67`, and patch 0196 for FRINT32Z in `m27-hw-68`). T0SZ and T1SZ 17 give processes `0x7ffffe000000` (131,067 GiB) and 1,024 GiB in one range (32 GiB before), past `Gigacage::ensureGigacage()`; 376,079 FRINTTS emulated with no SIGILL | Done |
| Install the App cryptex | **Done** (`tools/cryptex`, `m27-hw-67`, `m27-hw-68`). `Cryptex1,AppOS` laid out under `/System/Volumes/Preboot/Cryptexes/App` (3,254 entries, Safari's signature valid); Safari opens in 19.5 s | Done |
| A null audio output | **Done** (`DtvNullAudio`, `tools/audio/null`, `m27-hw-67`). "Raspberry Pi Null Audio" (2 channels, 48,000 Hz, Virtual), default output device; `afplay` of a 1.49 s sound returns in 3.15 s | Done |
| Then measure Safari | Measured in Safari itself (`m27-hw-73`, `dtvpacjit=1`): integers 6,736 ms, floats 253, sort 242, JSON 80, DOM 203, an idle page 60.6 images a second, canvas 2D 59.9; with `dtvjscvt_fast=1` integers 3,357 ms (`m27-hw-92`). WebGL draws since `m27-hw-90`; the benchmark's CSS animation of 24 boxes runs at 42 to 44 images a second in a new Safari (`m27-hw-113`), where it ran at about 1 | S |
| JavaScript: FJCVTZS in the JIT's code | **Done** (patch 0200, `dtvjscvt_fast=1`, `m27-hw-92`): FJCVTZS is computed in the EL0 synchronous vector itself, before any register is saved, after Project Malum `f4919d3` (design only) — 117 ns each instead of about 230 emulated, 2,000,058 of 2,000,058 right, and Safari's integer test 6,806 → 3,357 ms; the conversion is checked against Apple hardware over 10.2 million cases (`tests/test_jscvt.py`). The JIT's signed calls and returns were rewritten in place by patch 0197 (`dtvpacjit=1`, `m27-hw-73`: floats 2,695 → 259 ms, sort 3,770 → 234) | Done |
| WebGL: ANGLE in WebKit's GPU process | **Done** (`dtvmetal_mac2=`, `m27-hw-90`): WebKit's GPU process asks our device `supportsFamily` 2002 (MTLGPUFamilyMac2) and ANGLE takes its Metal backend on macOS only from a device that answers yes — it heard no (`m27-hw-83`, `-84`) and the context was lost at creation. `dtvmetal_mac2=` answers yes for the programs named, and a draw into a view of a texture is written back through the texture it views (the canvas stayed white while `readPixels` was right). A known scene in WebGL 1 and 2: 9 of 9 pixels read back right and drawn on screen; a rotating triangle for 60 s at 58.5 images a second, no context lost; the bench page's WebGL 57.3 to 58.0 images a second | Done |

## 2. The screen

| Step | Why | Size |
|---|---|---|
| The monitor's own modes, from its EDID | **The EDID is read** (`DtvEdid`, `dtvedid=1`, `m27-hw-91`): the firmware refuses GET_EDID_BLOCK, the per-display tag answers on display 7 (HDMI1), and the monitor is the PiKVM's capture dongle, preferred 1920x1080 at 60 Hz (148.5 MHz), then 1280x720 at 60 and the established and standard modes; six sizes from 1024x768 to 1920x1080 are shown on the unchanged 1920x1080 signal, scaled by the HVS (`dtvfbmodes=1`, `m27-hw-109` to `-112`). Next: the list used by hand in System Settings, HiDPI modes, a signal that changes | M |
| Underscan | for televisions that overscan | S to M |
| Each frame by a flip of the HVS | **The flip is proved** (`DtvHvs`, `dtvhvs=2`, `m27-hw-75`): a list built as Pectin builds its own, at 0x600, taken by the HVS, then the firmware's again. Next: two buffers WindowServer's frames go to and a list armed per frame in `DtvMobileFramebuffer`, then drawing straight into the hidden buffer; the TFU's copy is 8.4 to 9.8 ms a frame today | M |
| The cursor plane without the race (Q184) | today it is off by default; then the cursor by the HVS, after the flip, as Pectin does (`drivers/display/cursor.hpp`, `hvs_plane.hpp`) | M, then L |

## 3. Speed

| Step | Why | Size |
|---|---|---|
| The processor's clock and its governor | **Done** (`DtvClock`, `dtvclock=1|2|3`, `m27-hw-65`, `m27-hw-66`, `m27-hw-69`). The cores ran at the firmware's minimum, 1,500 MHz; now 2,400 MHz under load with a 10-level governor and an 80 °C guard (at most 68.0 °C under 90 s on four cores, throttled word 0). Moved window 37.3–39.6 to 45.0–48.8 images a second; Chess 132 to 213–214 images in 40 s (78 to 44 ms an image) | Done |
| The GPU's clock | **Answered** (`m27-hw-76`): two compute loops of 8 and 13 instructions an iteration, timed against the system timer, take 32 and 52 cycles an iteration at 1,150 MHz (848 and 1,370 ms for 30 million; the difference alone gives 1.150 GHz), with the firmware reporting 500 MHz. The GPU already works at its maximum: asking V3D or CORE for more changes nothing (`m27-hw-77` to `m27-hw-79`), and Chess's 32 ms on the GPU are held by something else | Done |
| Measure where a Chess frame goes | **Done** (patch 0198, `dtvgpu_jobtime=Chess`, `m27-hw-86`): three render jobs a frame, medians bin 1.71 and render 3.68 ms, bin 0.75 and render 1.91, bin 1.17 and render **12.00** for the main pass. `fsChess`'s constant 3x3 shadow loop now unrolls (`3d75310`: the loop cap spares proved-bounded loops): 28 ms of GPU an image instead of 32 (`m27-hw-87`). Chess draws when its pieces move (about 5 images a second on average, a `sample` finds it waiting on its engine); a frame costs 43 ms on the submission thread, 28 of them on the GPU | Done |
| The copy out of each frame | **Done** (`dtvmetal_gpuout=1`, `dtvgpu_import=1`, `m27-hw-120`): the drawing stays in the plug-in's own texture and a GPU job copies it to the surface, where the processor took 9 to 17 ms. With the period counted from the end of the last frame (`dtvfbpace=1`), a moved window runs at 49 to 55 images a second on a fresh desktop (26 to 30 with several glass windows open: 24 GPU jobs a frame) and Chess makes 243 to 251 images in 40 s. Drawing in place (`dtvgpu_import=2`, `m27-hw-88`) stays slower. Left: the copy to the console (5 ms), which a flip of the HVS removes | Done |
| The kernel's submission without waiting | **Done** (`dtvgpu_queue=1`, patches 0203 to 0205 and 0208, and `dtvmetal_fence=1`): the jobs are queued, a kernel thread runs them, and the next command buffer is encoded meanwhile. Translucent boxes in Safari 6.5 to 20–23 images a second, Grapher's Toroid about 1 to 4.3 (`m27-hw-119`, `-120`). Left: bins of one job over the render of another, off; Toroid's 4,096 compute jobs a frame, to be grouped | Done |
| First-draw compiles | a cold boot spends tens of seconds compiling shaders the disk cache does not hold yet. In WebKit's GPU process a variant of CoreAnimation's shader is now made by partial evaluation, 1 to 16 ms instead of about 50 (`m27-hw-113`); the first second of an animation still waits. `dtvmetal_varcache=1`, off, keeps finished variants on the disk and finds part of them (`m27-hw-98`). Next: the first specialization of each pipeline | M |

## 4. Applications that fail in small ways

| Step | Why | Size |
|---|---|---|
| OpenGL | **Done** (`dtvgl=1`, `m27-hw-94`): Apple's renderer makes its functions with `newFunctionWithGLCoreIR:inputsDescription:functionType:`, GLCoreIR records the plug-in could not read (`m27-hw-82`); they are now converted on the board with Apple's own converter (`libGLDPlugin32023` and GPUCompiler's `libLLVM`) to AIR, and a CGL context draws its triangle (centre 0 255 0, corner as cleared). A program that touches OpenGL must be named in `dtvmetal_apple5=` (Chess aborted, reopened at login, "Unknown GPU"), so `dtvgl` stays out of the reference; Grapher draws its 3D and 2D documents in a window, the heaviest tried at about one image a second (`m27-hw-112`) | Done |
| Preview's white picture | **Done** (`dtvmetal_ci=`, `m27-hw-94`): with a Metal device Core Image dereferenced NULL in `CIKernelReflection::consolidate` (`m27-hw-85`, `-86`) because Metal answers a `[[stitchable]]` function's arguments and return type only through the device's compiler, nil here; the plug-in now builds them from the function's AIR. Core Image stitches its program and runs it on the V3D (the probe's pixel 8 34 81 255 as on an M4), and Preview shows a PNG and a HEIC whole, the HEIC filling tile by tile in about 75 s | Done |
| QuickTime Player without a movie | No window in 30 s when opened alone (`m27-hw-85`); given a movie it shows it, first image decoded. The Open panel itself works (`m27-hw-87`: drawn whole, from a program of ours), so the cause is QuickTime's own | S to find |
| Metal features apps ask for | **Heaps, swizzled views and 4x MSAA done** (`m27-hw-82`, `m27-hw-85`: 24 of 24, 8 of 8, 10 of 10 on the board; MSAA offered by name, `dtvmetal_msaa=`). Left: `Depth24Stencil8` (Apple's GPUs have none either), ASTC, argument buffers | M each |
| Compute without faults | On in every reference boot (`dtvgpu_csd=1`): no compute fault in the night's boots (`m27-hw-80` to `-87`, Chess's blur about 25 dispatches a second, two hours of applications). Still behind the argument; to be made the default after a longer run | S |

## 5. The board's devices

| Step | Why | Size |
|---|---|---|
| An evening on a real Wi-Fi network | **55 minutes done** (`m27-ssd-06`), until the shutdown; the speed from macOS's menu was not measured | S |
| A real NVMe disk on the board | used under QEMU only; the lost wake-up seen on GitHub's Mac runner is **done** (it was the test's fake in `tests/nvme_host.c`, guarded by `test_wakeup_window`); remaining: a real disk on the board, then PCIe Gen 3 and one mapping a request, as Pectin did | S to M |
| A FAT or exFAT key | `diskutil` offers both; never tried | S |
| Sound on HDMI | **Works**, behind `dtvhdmiaudio=3` (`DtvHdmiAudio`, after Pectin `drivers/audio/`, and the Core Audio plug-in `tools/audio/hdmi`, `m27-hw-101`): a 1 kHz tone played by `afplay` is recorded whole by the PiKVM's capture dongle, -23.0 dBFS RMS as expected, with Chess open too. The DMA plays it, once given this stepping's request line, 13: 47,975 frames a second, none lost, about 5 ms of processor a second; the volume and the mute act (`m27-hw-109`). Left: an endurance with sound, a real television | M |
| Apple's own USB stack on RP1 | **the whole desktop ran on it**, disk included, behind `dtvusb=apple` (`m27-hw-251`, `-259`); left: hubs, keys, audio devices, then the everyday profile | M |
| Join from the macOS Wi-Fi menu | **done**: WPA2 and WPA3 networks joined from there (`dtvwifi=2`, `m27-ssd-05`, `-08`). **Bluetooth is done** in macOS's own settings, a speaker paired and heard (`m27-hw-289`), Apple's Magic Mouse used (2026-12-27) | done |
| Small properties | **Done** (`DtvSysInfo` and `IOPrimaryInterface`, `m27-hw-65`, `m27-hw-66`). `IOPrimaryInterface` reads Yes on `en0`; `DtvSysInfo` (`dtvsysinfo=1`) publishes `effective-production-status-ap`, the memory's maker (Micron, JEDEC `0xff`), the firmware's version, and `cluster-type` / `p-core-count` on the live registry (`cluster-type` does not change System Information, which reads `hw.perflevel0.name`) | Done |

## 6. The kernel

| Step | Why | Size |
|---|---|---|
| Count the traps | **Done** (`m27-hw-87`): 22.9 million in the first 909 s, 116.7 million in 2 h 06; about 14,100 a second at rest and under the applications (mostly `retaa`/`retab`), 0.3 % of one core | Done |
| corecrypto's PAC words | they trap at each execution, as its self-test must see Apple's bytes; Malum rewrites them when the self-test does not run, and reports boot traps from about 59 million to 1.7 million. A security decision first | M |
| Hold the desktop for hours | **Two hours done** (`m27-hw-87`): 34 rounds of six applications opened and quit, all up every round, WindowServer the same process, no crash, no panic, no GPU fault. **Three hours with Safari and WebGL done** (`m27-hw-97`): 60 rounds, the scene right in every one, the same result. With the `daily` profile and the GPU's queue, 3 h 10 when it was read, still running (`m27-hw-122`, `20261222-031942`): 49 rounds, 2.8 million GPU jobs, none failed, no crash. Next: a whole night, read to its end | M |

## 7. Installing it

| Step | Why | Size |
|---|---|---|
| The image made end to end by the recipe | parts are still done by hand | M |
| An installer | **written** (`tools/installer`): its disk started a Pi 5 by itself on 2026-12-27 (`m27-ssd-01` to `-08`); a whole run from the restore image and an application with a window (`tools/window`) since; since Beta 06 it makes a disk with no tool of Apple's, on Linux from the Terminal, and since Beta 07 on Windows with the window; left: an `update` command, a window for Linux, a real drive written from Windows and from Linux, a second person, a second board | M |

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
