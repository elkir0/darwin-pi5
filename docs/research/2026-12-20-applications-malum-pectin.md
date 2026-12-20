# Applications on the board, the other projects' branches, and the small faults (2026-12-20)

<!-- SPDX-License-Identifier: MIT -->

This note gathers what [`ROADMAP.md`](https://github.com/elkir0/darwin-pi5/blob/main/ROADMAP.md) is built from: a first try of Apple's applications on the Pi 5,
a reading of every branch of Project Malum and of Pectin's recent work, and an analysis of the small faults left
open. Nothing was corrected in this session.

## 1. Apple's applications on the board

Set `m27-hw-62` (`uart_20261220-154835`): the reference `m27-hw-61` with a Metal device for Safari, WebKit's GPU
process, Maps and Grapher (`dtvmetal_procs=`). Each application was opened from the guest, one at a time; the time
is until its first window is on screen; the processor is read 10 s later.

| Application | Window after | Processor idle | What it showed |
|---|---|---|---|
| Grapher | 8.1 s | 96 % | a window on screen, **nothing drawn** in it (Grapher uses OpenGL) |
| Maps | 12.0 s | 73 % | drawn through our Metal device: its grid and its panels; no map, as our guard keeps it off Apple's servers |
| Photos | 10.0 s | 95 % | its welcome window, right |
| Calculator | 11.2 s | 92 % | right |
| TextEdit | 9.1 s | 89 % | right |
| Freeform | under 60 s | 95 % | its welcome window, right |
| System Settings | 11.0 s | 75 % | right |
| Activity Monitor | 8.5 s | 90 % | right |
| Preview | 12.5 s | 91 % | the picture, with **one white rectangle** over a part of it |
| QuickTime Player | none | 92 % | **no window** (with no document it should show an open panel) |

No crash, no GPU fault and no panic in the boot. The screenshots are kept with the run's logs.

### The web

- **Safari is not on our disk.** macOS 27 keeps Safari and the services it needs in the App cryptex, which the
  recipe of our image does not install. Pectin installs it in Preboot (its commit `639afea`).
- **WebKit itself stops at once.** A small program of ours with a `WKWebView` on a local page: the page's content
  process dies before it draws (`EXC_BREAKPOINT`, then `SIGKILL`), in `Gigacage::ensureGigacage()` of
  JavaScriptCore, called from `WTF::initialize()`. Gigacage reserves very large ranges of address space at start.
- **Why it cannot.** A process of ours has 39 bits of address space, `0x102bdc000` to `0x7fffe00000` (507 GiB; a
  Mac has 47 bits), and the largest range a program could reserve was 32 GiB, at `0x380000000`; 64 GiB was refused,
  with or without the extended-addressing entitlement. The cause is in `docs/facts.md`: the board header asks for a
  sub-page L1 table (T0SZ 25), where Apple's `VMAPPLE.h` uses T0SZ 17 (patch 0124 gives processes the whole 39
  bits). That Gigacage asks for more than 32 GiB is read from its failure and its source, not measured.
- The same page on this Mac: JavaScript in 12 to 190 ms a test, canvas, WebGL, CSS and scrolling at 60 images a
  second. It is the reference for when the board gets there.

## 2. Project Malum's branches and Pectin

Malum `main` at `b576465` and all eleven branches; Pectin at `3c57ff2`, its drivers read again by another session the
same day for what can be taken (the clock, the flip, the sound, the cursor). Read by two workers of the fleet, each
claim with a file or a commit on both sides; the ones this roadmap leans on were checked again by hand. Their
numbers are theirs.

**The branches.** Five (`feat/apple-usb`, `feat/desk`, `feat/fan`, `feat/pectin-adopt`, `qa/engineering-foundation`)
have nothing that `main` has not. `wip/gpu-canary` (29 commits) and `wip/gpu-desktop` (24) are a GPU daemon that
`main` has since dropped for in-process compilation, as ours does. `wip/pectin-next` (13) holds an AES accelerator
and a persistent EAN and xART store that `main` does not carry. `feat/milestone-b-platform` and
`legacy/ravynos-bringup` are older snapshots whose content reached `main` in other forms.

**What they have that we lack**, the ones that matter, in the order a user would meet them:

| What | Theirs | Ours | Size |
|---|---|---|---|
| Safari's App cryptex installed | Pectin `639afea` | not installed | M |
| The monitor's own modes, from its EDID, and underscan | Malum `display_modes.hpp`, `1c006ec`; Pectin reports 1440p at 144 Hz | one announced mode, 1280x800 at 60 Hz (`DtvMobileFramebuffer.cpp`) | M |
| A null audio output, so that videos with sound play | `malum-audio/null/`, public API only | no audio device at all | M |
| Apple's own USB stack on RP1 (every device class) | `malum_usb=apple`, from Pectin `0fdb947` | our xHCI core and one driver per class | L |
| The macOS Wi-Fi menu (`IO80211Controller`) | `malum_wifi=native` | a root tool; joining tested only against a fake card | L |
| Bluetooth | `malum_bt=1` | none | L |
| An installer | `malum-install`, Pectin's guided installer | none: a lab notebook | L |
| Faster NVMe writes, PCIe Gen 3 | Pectin `f443c6e`, `1cc64d5`; they report 30 to 391 MB/s | Gen 2, used under QEMU only | S |
| corecrypto's PAC words rewritten when the FIPS self-test does not run | Malum `940bb43`; they report boot traps from about 59 million to 1.7 million | corecrypto is kept out of our pager on purpose (patch 0143), so its PAC words trap at each execution | M |
| MSAA 4x, heaps, `Depth24Stencil8`, ASTC | Malum `MalumV3DMetal.m`, Pectin `3ada6e3` | refused by name | M each |
| Asynchronous GPU submission to the kernel | Malum's queue of `main` | our plug-in commits from a thread of its own (`dtvmetal_async=2`, in every set of the board), but the kernel's submission waits for the GPU (patch 0069) | L |
| `IOPrimaryInterface` on `en0`, the production status in `/chosen` | Malum `b576465` | neither | S |
| The processor's clock asked of the firmware, then a governor | Pectin `drivers/power/cpu_dvfs_governor.hpp`; they read that the turbo lasts 60 s, in a range of 1,500 to 2,400 MHz | never asked nor read: our cores may run at 1.5 GHz, not measured | S, then M |
| Each frame shown by a flip of the HVS, with two buffers | Pectin `drivers/display/display_bcm2712.cpp`; they measured 5.7 ms for the copy it avoids | a TFU copy of 5.3 to 5.6 ms a frame | M |
| Sound on HDMI | Pectin `drivers/audio/`, in part by their account | none | M |
| The kinds of the cores and the memory's maker for System Information | Malum `sysinfo_pi5.cpp` | not done | M |

**Faults of theirs that we already had, or never had.** The GPU's free address ranges were dropped once a list of
512 was full (Malum `fd46772`): ours had the same fault with 1,024 and has been corrected since patch 0190 (one
more range than there can be buffers); what neither has is a count of refused buffers and one retry after freeing
caches. Their reading of `read()` without a sampler (`fba74e9`) is right by construction here. Their cursor and
compositor faults are in code we do not have.

**What could go to them**, if the author wants it: Mesa patches 0019 to 0021 (the multiply in a branch is a fault of
Mesa itself), the emulation of tessellation as a grid, the protocol of the SMC as macOS 27's libSMC reads it, the
measured quieting of the services, and the kernels of known results used on the board. Nothing was sent.

## 3. The small faults, one by one

| Fault | Where it shows | What is known | Size | When |
|---|---|---|---|---|
| WebKit's content process stops | every web view | 39-bit address space, largest range 32 GiB (above) | M to L: a 47-bit map changes the pmap's tables | first |
| Safari absent | Applications | the App cryptex is not installed | M | with the above |
| OpenGL draws nothing | Grapher | the window is on screen and empty; OpenGL goes through a renderer we have not traced | M | after the web |
| A white rectangle in Preview | a HEIC picture | Preview has no Metal device here; one tile of the picture is not drawn; video decoding services start (`VTDecoderXPCService`) and may fail for it (inferred) | S to find | soon |
| No window in QuickTime Player | with no document | its open panel service starts and nothing is shown | S to find | soon |
| The NVMe core's thread can sleep with a command in flight | `tests/test_nvme.py` on GitHub's Mac runner, 2 runs of 5 | "the thread went to sleep indefinitely while a command is in flight": a lost wake-up in the core, or in the test's timing | S to M | before NVMe on the board |
| Compute jobs fault | `dtvgpu_csd=1` | 190 and 171 MMU violations a boot (`HIL_JOURNAL.md`), so compute stays off by default | M | with the GPU work |
| The cursor plane is a race | `dtvfbcursor=1` | Q184: WindowServer sometimes falls back to the software cursor | M | with native scanout |
| A threadgroup pointer made into an integer and back | ggml and llama.cpp's kernels | refused with a sentence | M | when compute apps matter |
| `front_facing` taken as an 8-bit value | one test shader of Malum | an assertion in builds with assertions; the release build is probably right, not checked | S | with the next translator work |
| The front face in softpipe | QEMU only | always false: softpipe takes FACE as an input, ours is a system value (inferred) | S | low |
| An array mixing two kinds of memory | one test shader of Malum | accepted where it should be refused; real Metal does not make it | S | low |
| A clear of all eight colour targets | builds with assertions | an assertion in `v3dx_rcl.c`; nothing seen in release builds | S | low |
| One entry point a module | a library of 70 kernels in one module | each function of a `.metallib` has its own module, so no effect seen | S | low |
| `madsat` on 64 bits | one kernel of ours | refused with a sentence | S | low |
| Texture swizzles | views that reorder channels | only the identity is honoured | M | with the next app that needs it |
| Argument buffers | apps that need tier 2 | recorded only; every tier answered no | M | later |
| The trap rate is not known | `dtvtrap=1` | it counts by class but no total was ever written down | S | before the corecrypto question |
| QEMU's counter | under QEMU | 62.5 MHz where macOS's userland expects 24 | S | low |
| An empty volume "Hardware" on the bench's disk | the desktop | left from a trial; deleting it is the author's call | S | when the author says |
| The README says the clock is only read | `README.md` | patch 0179 writes it, rate-limited; the write was never tried on the board | S | with the next documentation pass |
| Our script loop in the guest stops | the bench | after the 241st script of a boot it took no more | S | before the next long session |
