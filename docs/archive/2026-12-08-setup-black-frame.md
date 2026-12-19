# Why the frame of tvOS stays black under QEMU

Study of 2026-12-08, gate G1c ([ADR 0012](../decisions/0012-resume-behind-two-gates.md)): under QEMU,
`PineBoard` launches `Setup` and `backboardd` presents, and the frame is black.
The question was whether the surface that `backboardd` presents is black, or whether the copy to the
framebuffer is wrong, and what is missing for a picture.

Method: QEMU first (the bench belongs to the session of gate G2b), then one boot of the board with
the scaler, on the author's agreement ("On the board, with the scaler").
The kernel is the tree through patch 0070 with diagnostics of this study, built from a worktree of
the clone (`setup-frame`, `../darwintv-xnu-setup`); `third_party/xnu` was not touched.
The root is `root-nowd.img` of the night of 2026-12-07 (the machine identifier, the language data,
the owners of the system volume, and `FBDisableWatchdog` in the preferences of a copy), booted with
`qemu-display-prop.sh` (`notes-t3/s4/qemuroute/`, beside the IPSW).
Apple's binaries were read where they lie, in the system volume of the IPSW mounted read-only and
in the dylibs that Xcode's `dsc_extractor` takes out of its dyld cache (outside the repository,
`notes-t3/s4/setup/dsc/`); nothing of Apple's enters the repository.
No state of activation or of first setup was written, and nothing contacted Apple.

## The answer in one paragraph

CoreAnimation draws.
`backboardd` renders every frame of tvOS into a surface of its own, with the processor, and then
asks the memory-to-memory scaler of the Apple TV (`AppleM2ScalerCSCDriver`, through
`IOSurfaceAccelerator.framework`) to move that frame into the surface the display shows.
Our kernel has no such service: the move fails, QuartzCore cancels the swap, and the surface named
in the rare swaps that do end was never written.
Shown directly, the surface `backboardd` draws holds the Apple logo and the progress bar of the data
migration.
So the black is in our kernel: a service is missing.
`Setup` itself is a separate matter: under QEMU its main thread waits on `lockdownd`, which waits on
FairPlay, from the launch of its scene.
With a scaler of ours the boot screen of tvOS is on the framebuffer of QEMU, and on the HDMI of the
Pi 5; there the screen then stays on the boot logo, first because the main thread of `PineBoard` is
held in the media framework while `mediaserverd` dies in a loop, and, with that server kept up, on
`lockdownd` and FairPlay, as under QEMU.

## Measures

### 1. What `backboardd` draws, and what it presents

The kernel of boot `sf-a` counts, for each surface a client unlocks for writing, its words of 32
bits (`dtvsurf_stats=100`: the first three unlocks of each surface, then every hundredth), and the
words of the surface each present copies (`dtvfb_stats=50`); it also counts the swaps begun (selector
4 of the display), ended (5) and cancelled (52).

| Line of `logs/qemu_20261208-sf-a-stats.log` | Reading |
|---|---|
| `backboardd create id 2 1920x1080 … keys 10`, `id 3 … keys 11`, `id 4 … keys 10`, `id 5 … keys 11` | the four surfaces of `backboardd`, as in every boot since 2026-12-07 |
| `backboardd unlock 1 of surface 2 1920x1080: 2073600 nonzero, 2073600 with alpha, or 0xffffffff and 0xff000000` | a whole frame: every pixel opaque, some white |
| `backboardd unlock 2400 of surface 4 …: 2073600 nonzero …` | the same at each unlock of surface 4, about one per frame |
| `present 0 swap 20 layer 0 surface 3 1920x1080: 0 nonzero, 0 with alpha` | the surface named by the swap holds nothing: never written |
| the same for presents 1 to 7 | surface 3 stays empty |
| `backboardd swaps begun 14000, ended 12, cancelled 13987` | nearly every swap is begun and cancelled |

So the copy of `DtvFramebuffer.cpp` is faithful (it copies the surface the swap names), and the
surface it is told to copy is empty, while the frame `backboardd` drew is in another surface.

### 2. The frame that is drawn

Boot `sf-b` adds a diagnostic, `dtvfb_rendered=1`: the display copies, ten times a second, the
surface `backboardd` last unlocked for writing, whatever the swaps name.
The framebuffer of the guest then shows the Apple logo and the progress bar of the data migration,
the bar advancing (`notes-t3/s4/setup/frames/b-*.png` beside the IPSW; `logs/qemu_20261208-sf-b-rendered.log`).
That is the boot screen of tvOS, drawn by CoreAnimation with the processor: QuartzCore's software
renderer runs (its `sw_new_context` is present in the QuartzCore of tvOS 16.6), and no GPU is needed
for it.

### 3. Why the frame does not reach the display (QuartzCore of tvOS 16.6, read)

- `CA::WindowServer::IOMFBDisplay::finish_update()` renders into a surface and then calls
  `IOMFBDisplay::copy_surface()` to move it into the page of the display; when the copy returns
  false, it records an error code (`0xe00002d1`, built in the function) and the swap is not ended.
- `copy_surface()` goes through `CA::WindowServer::IOSurface::copy_iosurface()`, which creates the
  accelerator once (`IOSurfaceAcceleratorCreate(NULL, NULL, &display->accel)`) and returns false when
  there is none: there is no copy by the processor on that path.
  Its other branch calls `IOSurfaceAcceleratorTransformSurface`.
- `IOSurfaceAcceleratorCreate` matches `IOServiceMatching("AppleM2ScalerCSCDriver")` (or
  `AppleSRSDriver` when a sharpener is asked) and opens it with type 0.
- `CA::ScalerUtil::ScalerLimits::limits()` reads the property `IOSurfaceAcceleratorCapabilitiesDict`
  of that service (minimum and maximum sizes, maximum up- and down-scales).
- `CA::WindowServer::AppleDisplay::framebuffer_needs_intermediate(w, h, w', h')` answers false when
  the two sizes are equal, which they are here (1920x1080): the intermediate surface is not chosen
  for a scale. What makes tvOS render into a surface of its own and copy it is not read.

The user client of the scaler, as `IOSurfaceAccelerator.framework` of tvOS 16.6 calls it (its calls
into IOKit resolved through the stubs of the dyld cache): selector 1 transforms (a structure of 0x170
bytes, the source surface id at 0, the destination id at 4, an optional completion at 8, the source
rectangle in 16.16 at 0x28, the destination rectangle at 0x58); 0 captures (0x40 bytes); 2 and 3
abort; 4 sets a custom filter (0x20 bytes); 5 answers an id; 7 configures statistics; 8 runs kernel
tests; 9 reads a histogram. A completion is an IOKit async result on the notification port of type 0
(`IOSurfaceAcceleratorGetRunLoopSource`).

### 4. Where `Setup` waits under QEMU

In boot `s4c-z` of 2026-12-07 (`logs/qemu_20261207-s4c-z-setup.log`) the sampler of 0060 took
`Setup` ten times; the line of its main thread is longer than the others and the serial line joins
it to the next, so `tools.dyldcache place` drops it. Placed by hand, the ten samples are the same:
`recvfrom` ← `liblockdown` ← `lockdown_enable_wireless_pairing` ← `Setup` ← `TVServices` ← `Setup`,
from the launch of the scene.
So under QEMU `Setup` never returns to its run loop, and the content of its scene is never
committed; on the board (2026-12-08, 01:38) its main thread was in its run loop.
The main thread of `lockdownd` waits for the reply to a MIG request that its obfuscated part sends;
read again at `0x10002b38c`, the `0x1513` stored there is the `msgh_bits` of the header, and the
message id is the high word of the constant at `0x1000cce88`: **1203**, a request of 24 bytes with no
argument and a reply of 60 bytes. Nothing further was read on that side: it belongs to FairPlay.

## Answers

1. **The surface presented is black because it is never written; the copy is right.** The frame
   `backboardd` draws is complete, in another surface.
2. **CoreAnimation renders with the processor.** The boot screen of tvOS is drawn. `Setup` launches,
   but under QEMU its main thread waits on `lockdownd` (and FairPlay) before its scene draws anything.
3. **A service of our kernel is missing: the memory-to-memory scaler**, `AppleM2ScalerCSCDriver`,
   through which QuartzCore moves each frame into the page of the display.

## The fix: a scaler of ours, by the processor

`iokit/Kernel/arm/DtvScaler.cpp` and `dtv_scaler_copy.c` (worktree `setup-frame`; written by a
fleet worker, AGY Neon, from a brief of the main session that carried the ABI above, then read and
built by the main session): a built-in service registered as `AppleM2ScalerCSCDriver` on
`IOResources`, which publishes `IOSurfaceAcceleratorCapabilitiesDict` (sizes 1 to 16384, scales up
to 16) and whose user client answers the selectors above. Selector 1 looks both surfaces up in our
`IOSurface` (`dtv_surface_copy()`), clips the two rectangles to them, copies rows when the sizes are
equal and samples the nearest pixel otherwise, then sends the completion to the notification port
when the request carries one. `dtvscaler=0` turns it off. The copy routine is plain C, built on the
host with the kernel's warning flags and tested there under ASan and UBSan
(`dtvtest/scaler/run.sh`: 70 checks).

Boot `sf-c` (`logs/qemu_20261208-sf-c-scaler.log`), the same root and arguments as `sf-a`:

| Line | Reading |
|---|---|
| `dtv scaler: AppleM2ScalerCSCDriver registered (transfers by the CPU, nearest-neighbour scaling)` | the service starts |
| `dtv scaler: backboardd opened the scaler` | QuartzCore finds it |
| `backboardd transform 1: src 2 (1920x1080) rect 0,0 0x0 … -> dst 3 (1920x1080) rect 0,0 0x0 cb=yes -> 0x0` | the frame moved from 2 to 3, whole surfaces (rectangles left at zero), with a completion |
| `transform 2: src 4 … -> dst 5 …` | the second pair: 4 into 5 |
| `swap 1 layer 0 surface 3`, `swap 2 layer 0 surface 5`, then 3 and 5 in turn | the display now alternates two pages, as on the phone of ios-sweet |
| `present 0 swap 1 layer 0 surface 3 1920x1080: 2073600 nonzero, … or 0xffffffff and 0xff000000` | the surface presented holds the frame |
| `backboardd swaps begun 1000, ended 999, cancelled 0` | no swap is cancelled any more |

The framebuffer of the guest shows the boot screen of tvOS, the Apple logo and the progress bar of
the data migration, through the display path of the kernel: `backboardd` draws, our scaler moves,
`IOMobileFramebuffer` swaps, `DtvFramebuffer` copies.
The bar advances for six minutes (the mean of the frame from 2.99 to 3.26); at +391 s of the watch,
when the migration ends and `PineBoard` launches `Setup`, the bar goes and the logo stays, to the end
of the boot (1,261 s, no panic): `backboardd swaps begun 15000, ended 14999, cancelled 0`.

## After `Setup` launches

`Setup` launches as before, and its main thread is where it was without the scaler: the nine
samples of boot `sf-c` show it in `recvfrom` under `lockdown_enable_wireless_pairing`, at the same
offsets in the cache (pc `0x18517ab44` and lr `0x18ca607a8` with the slide `0x4df4000`, which are
`0x185a56b44` and `0x18d33c7a8` with the slide `0x56d0000` of boot `s4c-z`).
The first scene of `Setup` is never drawn, and `backboardd` keeps the boot logo.
So under QEMU the screen of the first setup is behind `lockdownd`, which waits on FairPlay: the
study stops there, as asked. What the scaler gives under QEMU is the boot screen of tvOS, a frame of
Apple's interface drawn by the processor, not the screen of the first setup that G1c names.

The board differs: there, on 2026-12-08 at 01:38, the main thread of `Setup` was in its run loop at
every sample, its scene launched, and the frame black. The cause measured here (no scaler) is on the
board too, as the kernel is the same; the next section is the test.

## On the board, with the scaler (2026-12-08, 08:26)

The author agreed to a boot of the board ("Oui, sur la carte"); the session of G2b, which holds the
bench, was told before. The kernel of boot `sf-c` packed for the Pi 5 (`--board pi5`, the arguments
of the boot of 01:38 with `dtvfb_stats=100 dtvsurf_stats=1000`, `dtvfb_hold` and `dtvgpu` off), the
loader and the tree of the boot of G2a, the card as it was (its owners, the keybag, the job cache;
nothing written to it). One run of 900 s (`logs/uart_20261208-082629.log`; boot times below are from
power-on, the capture starting 5.57 s before it), and HDMI captured every 100 s or so
(`logs/screen_20261208-sf-board-t*.jpg`).

| Boot +s | What |
|---|---|
| 44.4 | `dtv scaler: AppleM2ScalerCSCDriver registered`, 0.2 s after the banner |
| 77.6 | `backboardd` opens the display |
| 108.4 | `dtv scaler: backboardd opened the scaler`; `transform 1: src 2 (1920x1080) … -> dst 3 … cb=yes -> 0x0`; `swap 1 layer 0 surface 3`; `present 0 … 2073600 nonzero` |
| 100 (HDMI) | the four bands of the service (`dtvfb_pattern=1`), before the first present |
| 200, 300 (HDMI) | **the boot screen of tvOS on HDMI: the Apple logo and the progress bar of the data migration**, the bar further at 300 than at 200 (mean 3.15, then 3.22) |
| 339.8 | `swaps begun 13000, ended 12999, cancelled 0`; then the frame stops changing |
| 346.6 | `PineBoard` makes its surfaces (the migration has ended) |
| 375.5 | `Setup` is up (the first sample that finds it) |
| 380 to 850 (HDMI) | the Apple logo alone, the bar gone (mean 2.77 in every capture) |

No panic; `mediaserverd` died 87 times (signal 11 at the address `0x390`, Q61), `assetsd` and
`softwareupdated` once each.

Where the three processes wait (the sampler of 0060, the main threads placed by hand since the
serial line joins their long lines to the next):

- **`Setup`:** in its run loop at every sample (`UIApplicationMain` → `GSEventRunModal` →
  `CFRunLoopRunSpecific` → `mach_msg`), as at 01:38. It is not held: its scene is not shown.
- **`PineBoard`:** its main thread in `__psynch_mutexwait` at every sample from boot +375.5 to the end
  (nine of nine): a lock taken under `MediaExperience` (`FigSystemControllerGetTypeID+0x10e0`), from
  a `dispatch_once` of `SiriActivation` run on the main queue; another thread of `PineBoard` waits on
  the same lock from `MediaPlayer` (`MPTVOutCapabledAndPreferred`). Its main thread was at the same
  address at 01:38 (`0x1803867c8` once the slide is taken away, in both boots): this is not the
  scaler's doing. A queue of `PineBoard` still waits in `MCIsDeviceActivated` →
  `lockdown_copy_brickState` → `recvfrom`, as at 01:38.
- **`lockdownd`:** its main thread in `mach_msg` at the address of the request to FairPlay, at every
  sample.

So on the board the frames of tvOS reach HDMI, and the screen stays on the boot logo because the
main thread of `PineBoard`, the system shell that dismisses the boot screen and puts the scene of
`Setup` up, is held in the media framework, whose server `mediaserverd` dies in a loop on this
board (Q61); `PineBoard` also waits on the activation state through `lockdownd`. Which of the two
holds the boot logo is not separated by this run. The first is not FairPlay's: `mediaserverd` dies
on a property of an audio device that the board has not (`docs/facts.md`, "Why `mediaserverd` dies
on the board"), and ios-sweet, meeting the same fault (address `0x390` in the HAL plug-in
`/Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin`), moved that plug-in out of the directory in its
next root, marked "untested" in its notes (`NOTES.md:75-76`): a change of the root that the author
decides.

### The second boot: `mediaserverd` up (2026-12-08, 08:54)

The author took the card out ("Oui, je sors la carte") and put it back. In the reader of the Mac,
the volume `TVOS` mounted with its owners ignored: first, the fault of `mediaserverd` placed in
the plug-in (the instruction at `VirtualAudio+0xbd864` is `ldr x0, [x0, #0x390]`, the load base
`0x105f3c000` is a whole page, and the two return addresses of the backtrace follow calls), the only
plug-in of `/Library/Audio/Plug-Ins/HAL/`; then the plug-in renamed into
`/Library/Audio/Plug-Ins/HAL.disabled/` on the same volume (its binary's SHA-256 the same before and
after), and the card ejected. Nothing else was written. The same kernel and payload, 900 s
(`logs/uart_20261208-085420.log`, HDMI in `logs/screen_20261208-sf-board2-t*.jpg`):

- `mediaserverd` died **0** times (87 in the boot before); `assetsd` and `softwareupdated` once each.
- The main thread of `PineBoard` is in its run loop at every sample (`UIApplicationMain` →
  `GSEventRunModal` → `mach_msg`, fourteen of fourteen): the lock under `MediaExperience` is gone.
  A queue of `PineBoard` still waits in `MCIsDeviceActivated` → `lockdown_copy_brickState`.
- The main thread of `Setup` is now where it was under QEMU: `recvfrom` under
  `lockdown_enable_wireless_pairing`, eight samples of nine (the same offsets once the slide
  `0x15a50000` is taken away). From boot +681.7 s FrontBoard kills it every 20 s, twelve times:
  `0x8badf00d`, "scene-create watchdog transgression: application<com.apple.purplebuddy>", as under
  QEMU before `FBDisableWatchdog`.
- HDMI: the logo and the bar at +150, +250 and +330 s, then the logo alone from +380 s to +860 s.

So the media framework held `PineBoard` before `Setup` could reach its call to `lockdownd`; with
`mediaserverd` up, the board stands where QEMU stands: the scene of `Setup` waits on `lockdownd`,
which waits on FairPlay. The screen of the first setup is behind that wall on both, and this work
stops there, as asked.

## What the boots were

| Boot | Kernel | Arguments added to those of `s4c-z` | Log |
|---|---|---|---|
| `sf-a` | through 0070 and the diagnostics | `dtvfb_stats=50 dtvsurf_stats=100` | `logs/qemu_20261208-sf-a-stats.log` |
| `sf-b` | the same, and the copy of the drawn surface | `dtvfb_rendered=1 dtvsurf_stats=1000` | `logs/qemu_20261208-sf-b-rendered.log` |
| `sf-c` | the same, and the scaler | `dtvfb_stats=100 dtvsurf_stats=1000` | `logs/qemu_20261208-sf-c-scaler.log` |

Each ran 1,260 s on `root-nowd.img` with `qemu-display-prop.sh`, the payload packed with
`--no-effaceable-storage --machine-identifier --upper-bank --ramdisk-base 0x90000000
--ramdisk-size 0x9C400000` and the kernel prelinked at the slide `0x2400000` with Apple's HFS+ and
its decompressor. The frames read with `tools.qemufb` are beside the IPSW
(`notes-t3/s4/setup/frames/`, `fbwatch-*.txt`), with the two diffs of the worktree
(`scaler.diff`, `display-diagnostics.diff`). A first boot of `sf-a` (`notes-t3/s4/setup/qemu-sf-a0-uninstrumented.log`)
ran a kernel built from a copy of the build directory of `third_party/xnu`, whose makefiles still
named the sources of that tree: it carried none of the diagnostics, and is not used here.

## What remains

- **The board:** the frames of tvOS are on HDMI (the boot screen). With `VirtualAudio.plugin` out of
  the HAL directory of the card, `mediaserverd` stays up and `PineBoard` goes on; the screen of the
  first setup then waits on `lockdownd` and FairPlay, as under QEMU (Q100). The card keeps the
  plug-in in `/Library/Audio/Plug-Ins/HAL.disabled/`; moving it back undoes the change.
- **The patches.** The scaler is one logical change (`DtvScaler.cpp`, `dtv_scaler_copy.{c,h}`, a
  personality, two lines of `files.arm64`); the diagnostics another (`dtvfb_stats`, `dtvsurf_stats`,
  the counts of the swaps, and `dtvfb_rendered`, which shows a surface the swaps do not name and is a
  tool of diagnosis only). Neither is committed or numbered: the author decides, and the session of
  G2b adds a personality to the same table.
- **Not read:** what makes the IOMFB display of tvOS render into a surface of its own instead of the
  page (the test of `framebuffer_needs_intermediate` is not it); the pixel format of the pages on
  Apple's hardware (here both are `BGRA`, and the scaler copies words without converting).
- **Outside this study:** the request of `lockdownd` to FairPlay (message id 1203) and the wait of
  `Setup` on `lockdownd`.
