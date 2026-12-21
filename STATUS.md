# darwin-pi5 status

What comes next is in [`NEXT_TASK.md`](https://github.com/elkir0/darwin-pi5/blob/main/NEXT_TASK.md). This page is the log of how
it got there, the latest state first; each entry was true on its date.

**2026-12-21, night: Metal features, and where a Chess frame goes.** The Metal plug-in gained heaps (accounting over ordinary allocations, 24 of 24 checks on the board, `m27-hw-82`), texture views with a swizzle (8 of 8 on the V3D, read and sampled), and 4x MSAA for the programs `dtvmetal_msaa=` names (resolved at `endEncoding`; a probe finds 152 edge pixels between the triangle and the clear colour, as an M4 does, `m27-hw-85`). Patch 0198 (`dtvgpu_jobtime=NAME`) times each GPU job of one program: a Chess frame is three render jobs, and the main pass's tile rendering takes 12.0 ms of the frame's 32 ms on the GPU (bins 1.2 to 1.7 ms, `m27-hw-86`). OpenGL over Metal makes a context on the V3D (`dtvgl=1` and `dtvmetal_apple5=`) that clears but does not draw: Apple's renderer hands its own IR (`newFunctionWithGLCoreIR:`), not a module (`m27-hw-82`). WebGL's context is lost at creation even with WebKit's GPU process on our device and told Apple1 to Apple5 (`m27-hw-83`, `m27-hw-84`). Preview's image view stops in Core Image's `CIKernelReflection::consolidate` when it has a Metal device and stays white without one; QuickTime Player shows a movie given to it, and the Open panel works (`m27-hw-85` to `m27-hw-87`). The loop cap of the shader translator no longer falls on loops with a proved trip count, so Chess's 3x3 shadow filter unrolls: 28 ms of GPU an image instead of 32 (`3d75310`, `m27-hw-87`). The desktop held two hours of applications opened and quit, 34 rounds of six, with no crash, panic or GPU fault, at about 14,100 traps a second (0.3 % of one core, `m27-hw-87`).

**2026-12-20, night: the cores at 2.4 GHz, and a web page.** The cores ran at the firmware's minimum, 1,500 MHz (`m27-hw-65`), and now reach 2,400 MHz under load with a governor (`dtvclock=3`, `m27-hw-66`, `m27-hw-69`): the moved window rose from 37.3–39.6 to 45.0–48.8 images a second (`m27-hw-64`, `m27-hw-69`), and Chess from 132 to 213 images in 40 s (`m27-hw-66`, 214 with the governor). A 47-bit address space (patch 0195, `m27-hw-67`) and the emulation of FRINT32Z (patch 0196, `m27-hw-68`) let WebKit run: Safari opens from the App cryptex now laid out in Preboot (`m27-hw-67`), a page's canvas draws at 60.1 images a second (`m27-hw-68`), JavaScript ran 35 to 550 times slower than on a Mac: the JIT runs in the content process, but each signed call and return of its code trapped (about 235 ns), as the pager that rewrites Apple's own code never sees it; rewritten in place at their first trap (patch 0197, `dtvpacjit=1`, `m27-hw-73`), the page's floats take 253 to 259 ms and its sort 234 to 242, in Safari itself too; its integer test stays at 6.9 s, 30 million FJCVTZS emulated. WebGL draws nothing. CoreAudio has an output device (`DtvNullAudio`, `m27-hw-67`), System Information shows the memory's maker (Micron) and the firmware's version (`dtvsysinfo=1`, `m27-hw-65`), and the translator's four small faults are fixed (`m27-hw-68`). The HVS, the display compositor, took a list of ours and showed a buffer of ours for 3 s, then the firmware's list again (`dtvhvs=2`, `m27-hw-75`): the first page flip; each frame is still copied by the TFU. The firmware reports the V3D at 500 of its 1,150 MHz, but timed against the system timer the GPU executes at 1,150 MHz while it works (`m27-hw-76`, two loops of known length): its clock is not what holds Chess.

**2026-12-20, evening: Apple's applications, and a roadmap.** Photos, Calculator, TextEdit, Freeform, System Settings and Activity Monitor open in 8 to 12 s and draw right; Maps draws through our Metal device, without maps (`m27-hw-62`). Grapher's OpenGL draws nothing, Preview leaves a white rectangle, QuickTime Player shows no window. Nothing web works: Safari is not installed (the App cryptex), and WebKit's content process stops in its Gigacage, as a process has 39 bits of address space here. With a reading of every branch of Project Malum and of Pectin's recent work, that is the new [`ROADMAP.md`](https://github.com/elkir0/darwin-pi5/blob/main/ROADMAP.md).

**2026-12-20, afternoon: the GPU's arithmetic is right, and the machine says its name.** Project Malum's shader tests, run through our translator, showed three faults; checking the corrections on the board with some 180 small kernels of known results showed more. Mended: 64-bit integers and constant tables (the program died), negative 8- and 16-bit numbers, the writing of half floats, threadgroup memory, integer vertex attributes, and a multiply in a branch, which is a fault of Mesa's `v3d` compiler (Mesa patches 0020 and 0021). All of them are exact on the board's GPU (`m27-hw-59`, `m27-hw-60`). "About This Mac" says Raspberry Pi 5 and Broadcom BCM2712, with the revision the loader reads from the firmware (`m27-hw-61`). The desktop lost nothing: 38 to 41 images a second in the moved window, no crash, no GPU fault.

**2026-12-20, noon: nothing runs for nothing.** The services of macOS that looped or crashed on the Pi 5 are quiet (`m27-hw-58`): three minutes after a start the processor is 95 % idle, where it was 43 % in the morning after ten, and no program has crashed. The moved window keeps 37 to 41 images a second, without the dips. macOS sees its disks and mounts them by itself (Q187), the voices of the speech synthesis live (kernel patch 0194), and the temperature of the chip and the speed of the fan are where a Mac's tools look for them (`dtvsmc=1`). `diskutil` answers, with Apple's `lifs.kext` in our kernel. Not tried: a key in FAT or exFAT, which the same extension should make readable. Chess still draws 3 to 4 images a second.

**2026-12-20, morning: the first application on the GPU.** Apple's Chess, written for Metal, opens from cold on the Pi 5 and plays against itself, drawn by the board's GPU with its reflections and shadows (`m27-hw-49`). A game drawn there runs at 3 to 4 images a second. A window moves at 32 images a second on average, 40 at the best. Faults that had nothing to do with it are gone: the Pi's counter ran at 54 MHz where macOS's userland is written for 24, so that programs which wait in a loop burned the processor; no program had OpenGL; the scheduler of background work hung at every start; Apple's push service crashed every ten seconds; "Macintosh HD" had no picture (Q180). Only the programs named in `dtvmetal_procs=` have the GPU: WindowServer, the icon service and Chess.

**2026-12-20, night: the GPU driver takes 8,192 buffers at once** (patch 0190). It had 1,024 places, of which the desktop alone
took 824. On the board (`m27-hw-37`): 7,575 buffers taken beside the desktop's 615, none lost, and a moved window keeps
its 32 images a second.

**2026-12-19, late: a window moves at 30 images a second.** It was less than one at eight in the evening (`m27-hw-21`, then `m27-hw-28`): the plug-in read every window again, uncached, at each draw, and the window server's main thread waited for the GPU to let go of its buffers. Folders and disks have their icons, drawn by macOS on the Pi 5's GPU (`m27-hw-20`). JavaScriptCore runs (patch 0187). The shaders compiled once can be kept for the next boot (`dtvmetal_cache=1`). Still missing on the desktop: the picture of the startup volume, which macOS looks for in a kext it cannot find (Q180).

**2026-12-19, night: the desktop has its clock, and the Pi 5 its own devices.** On the board, from the USB SSD and a kernel sent over the network (`m27-hw-12b`, kernel of patches through 0186): the macOS 27.2.1 desktop on HDMI about 4 min 45 s after power-on, with the menu bar's clock, Control Center and the network's icon (Q182: we had hidden the daemon that Control Center waits for), four cores, the GPU drawing it and copying each frame to the screen. Drivers of ours, each behind a boot argument: the fan, the real-time clock (read), the power button (pressed: macOS hears it), **the Ethernet** (DHCP, 220 pings of 220, kept on the local network), an NVMe disk (used under QEMU; the board's connector is empty). **The Wi-Fi** hears the networks of both bands on the board, with its proprietary firmware, which is in no repository; joining one is tested over a fake card only.

**2026-12-19, midday: the complete macOS 27.2.1 desktop, drawn by the Pi 5's GPU.** Wallpaper, windows, text, shadows, the Dock
and its glass, about 285 s after power-on, with no MMU violation and no panic (`m27-desk-14`, one boot of this image; the
previous image reached the desktop in three boots of three). The USB keyboard opens Spotlight and System Settings. About 2
images a second change on HDMI while it is used, 4 at most. Missing: the clock and Control Center (Q182), the disk icon's
image (Q180), the mouse of a composite USB receiver, the bright colours of some icons.

**2026-12-18, afternoon: the desktop rendered by the Pi 5's GPU.** With WindowServer's Metal on Mesa's v3d (`V3D 7.1.10.2`, `dtvgpu=1`, four cores, SSD base gpu11), the macOS desktop is on HDMI from about 12 min after power-on, in two boots (`m27-desk-7c`, `m27-desk-7`; `HIL_JOURNAL.md`); WindowServer no longer crashes (compute dispatches refused), but the texture unit still faults (MMU violations, client L2T) and compute is not run yet.

**2026-12-19, evening: an NVMe driver, used under QEMU.** `dtvnvme=1` brings an NVMe disk up as an `IOBlockStorageDevice` (`DtvNVMe` over the core `dtv_nvme.c`: one I/O queue pair, PRP lists, polled completions, a bounded time for every command and one reset-and-retry, a flush when the system asks for one, a shutdown notice at power off). macOS 27.2.1 wrote 68 MiB of random data to QEMU's `nvme` controller in three places, the last blocks of the disk among them, and the image read from the Mac has the same SHA-256 (`m27-nvme-01`). On the Pi 5 the connector (PCIe 1) is empty: its bring-up, ported from Project Malum, ends there in a quarter of a second (`m27-hw-12`); no disk was tried on it.

**Snapshot:** 2026-12-15 · **Phase:** pre-alpha · **The 13.5 route: frozen at its QEMU state**
(tag `macos-13.5-frozen`, [ADR 0022](decisions/0022-macos-27-on-xnu-12377-on-a-branch.md)).

This repository was imported on 2026-12-11 from DarwinTV at commit `4b3aaca` to carry the macOS
route on its own ([ADR 0016](decisions/0016-a-repository-for-the-macos-route.md)). DarwinTV,
the tvOS 16.6 port on the same board, is paused: its sessions' narrative, its tvOS gates and its
tooling are in DarwinTV's archive.

**2026-12-18: the macOS 27.2.1 desktop runs on the Pi 5.** From the USB SSD (the author wrote the `gpu7c` image on
it), with prelink `g1-hq4` and the boot line of QEMU's `m27-mu-58`, the board mounts the root through `DtvUSBBlock`
and draws a macOS desktop on HDMI: a wallpaper drawn by macOS, the Finder's menu bar with Spotlight, the Dock with five
icons, the « Macintosh HD » label, the cursor, and the Keyboard Setup Assistant opened for the USB keyboard — held
19 min on one core (`m27-desk-3`) and 23 min on four (`m27-desk-4`: `DtvCPU: 4 of 4 CPUs running`, the Dock 5 min
00.7 s after the first WindowServer's spawn against 8 min 55.6 s on one core), 0 panic. Still missing: the clock and
Control Center (Q182), the disk icon's image (Q180), and input from the bench (there is no HID link to the board).
**Next:** Metal on the V3D through Mesa instead of softpipe on the board, then software Metal against V3D on the
Pi 5; under QEMU, `dtvmetal_async` on four vCPUs (Q183): 0 panic and a desktop forming at T+55, but slower than one vCPU (Dock 35 min 54 s after the first WindowServer vs about 24 min) and command buffers up to 554 s behind their commit: no gain under TCG, the mode stays opt-in. Details: `configs/macos-27/lab/README.md`,
« The desktop on the Pi 5 »; facts in `docs/facts.md`; Q186 answered.

## What works (under QEMU, on our own kernel, 2026-12-15)

- **The session of uid 501 of macOS 27.2.1 opens on our kernel and lives without a crash (branch `macos-27`,
  2026-12-15, `m27-b87`):** with a local account laid in as files and the `Resources` the login chain asks for,
  `loginwindow` goes to the end of the login (the keychain and the keybag unlocked, the login transition complete)
  and launchd spawns under uid 501 `Dock`, `Finder`, `SystemUIServer`, `ControlCenter` and `WallpaperAgent`, once
  each: in `m27-b87` no exit and no crash of theirs, of `WindowServer` (one pid), of `loginwindow`, of `dmd` or of
  `iconservicesagent` in the whole boot. The kernel is the series through patch 0136 under `dtv_permissive=1`
  (ADR 0019: launchd's check-ins, an exit of status 0 traced, the SHA-3 group emulated, AMFI's code requirement, and
  the Sandbox stand-in's issue and consumption of an extension: the two patches 0135 and 0136 that let `cfprefsd`
  and `secinitd` work). The display is never put to sleep and the screen saver never starts (two lab preferences,
  tags `displaysleep=OFF-LAB` and `screensaver=OFF-LAB`). **No desktop is drawn yet:** the verifier answers
  `not-desktop` on every boot; in `m27-b84` to `m27-b86` a line at the top right came at T+20 to T+31 and the
  Dock's band at T+27, in `m27-b87` the frame stayed black (the session was slower: opened at T+15 min, the Dock
  had asked for no icon at T+23, Q168). **The work is paused since 2026-12-15 at `m27-b87`;** the exact state and
  the commands are in `NEXT_TASK.md`. B1 to B4 of the desktop are open.
  **2026-12-17:** the first desktop of macOS 27.2.1 is drawn (`m27-mu-37`, recipe in
  `configs/macos-27/lab/README.md`), and the full-desktop mission that followed it (`m27-mu-38` to `m27-mu-49`)
  is documented in the same file, with Q179–Q181 updated and Q182/Q183 opened in `docs/open-questions.md`.
  Outcome partial: the wallpaper extensions live and the `gpu5` store is accepted, four cores start, the
  `m27-mu-40` regression is fixed — but no wallpaper, no menu-bar right side, no Dock background, and the disk
  icon seen once (`m27-mu-47` T+35), not held. The reproduction boot `m27-mu-50` did not reproduce it
  (first WindowServer `SIGTRAP` at T+20, no session, white screen): the recipe is not stable yet.
  **2026-12-18 (night):** the usable-desktop mission (`m27-mu-51` to `m27-mu-59`, same file) named the two causes
  of `m27-mu-50` and took both out of the recipe (a void return in the Metal plug-in, fixed; `audiomxd`'s no-user
  loop starving the first WindowServer, hidden), drew the Dock's five tiles (`m27-mu-52`, `m27-mu-53`, `m27-mu-58`),
  and brought a working mouse to the desktop: USB HID (patch 0171, the kext `DtvUSBHID`) plus a hardware cursor plane
  (commit `78ab3af`) — in the best boot `m27-mu-58` macOS's cursor follows the injected move and a hover over the
  Finder in the Dock shows its label; tccd now attributes requests (patch 0172). Still no wallpaper, no clock or
  Control Center, no disk image, and the keyboard's reports reach IOHIDFamily with no visible effect. The
  reproduction of `m27-mu-58` (`m27-mu-59`): **not reproduced** (WindowServer fell back to the software cursor, `failed set_cursor_surface`; 23 040 full-frame swaps, black desktop at T+45; Q184).
  **Next:** why the keyboard has no effect, WallpaperAgent's in-process fallback (Q179), the ControlCenter restart
  test for the menu bar (Q182).
- **The macOS 27 route (branch `macos-27`, 2026-12-14, `m27-b57` to `m27-b60`):** the launchd services' check-ins
  are accepted again (patch 0131, under the permissive profile: 0 bogus check-ins, `runningboardd`'s handshake
  succeeds — Q140 and Q142 answered), and the boot's `os_log` is read after the boot (`scripts/harvest-boot.sh`
  with `tools.qemuboot harvest|logarchive` and `tools.uuidtext`, Q143).
- **The route's first frames** (`m27-b61`, 2026-12-14): with QuartzCore's shaders in the root (the recipe's
  `include-trees.txt`) and the 13.5 route's `dtvmetal_software=1`, `WindowServer` presents frames through
  `DtvMobileFramebuffer` (#1 to #18900 in 660 s), one process for the whole boot — Q144 answered: the aborts of
  `m27-b59`/`m27-b60` were QuartzCore asserting "metallib_url != nil", not BoardServices. The frame is black: no
  client draws yet. With AppKit's `SystemAppearance.bundle` in the root `loginwindow` no longer aborts but draws
  nothing after its set-up (`m27-b63`, Q145). `IOTimeSyncClockManager` registers with our `DtvNullEthernet`
  (`m27-b64`, Q141 answered; `clocksyncd` is still left out of the lab root).
- **The login window and an open session of macOS 13.5** (`m5-v24n`, then `m5-v25u` to `m5-v26z`):
  the user `dtv` logged in, with `WindowServer`, the Dock, the Finder, the menu bar and the
  desktop picture drawn on the framebuffer (`root-mac-v54.img`, kernel variant through patch
  0118, booted with `dtv_permissive=1` and the tags `security=PERMISSIVE-ADR0019`).
- **The walls of the session's daemons answered:** Q120 to Q129 (the entitlements of a process
  without `CS_VALID` — patch 0112, since raised by the reverting patch 0119; Quarantine — patch
  0115; the crash-looping daemons and geod — image files; the sleep panic and the pre-2001 clock
  — patches 0118 and the `--sleep-disabled` / `--host-time` options; the desktop picture —
  patch 0117, direct reads, code signatures, the HEVC decode; the Dock — the MPS framework tree
  and the `MTLCommandBuffer` conformance).
- **Open:** Q130, memory pressure — jetsam kills daemons and the Dock in loops in the 10 GiB
  guest whose RAM-disk root takes about 6 GiB.
- **The platform, verified on the bench unit** (Pi 5 Model B, 4 GB, rev `c04171`): the loader,
  XNU `xnu-8796.141.3` + `patches/` (0001–0119) to a root shell on the board (2026-12-06, 09:43),
  the card's driver, Apple's HFS+ as a root, the GPU through Mesa's `v3d` (gates G2a and G2b,
  2026-12-08), four CPUs by PSCI `CPU_ON`, network boot by TFTP.

## What does not work (the board)

- **No frame on the board's HDMI from macOS**, no GPU path through Mesa's `v3d` for the macOS
  route, no USB input: on the real Pi 5 the route stands at a root of macOS 13.5 out of the card
  to a shell (2026-12-11, 05:52, `logs/uart_20261211-055243.log`) and the multi-user boot of the
  same card running twenty `launchd` boot tasks before stopping at `EndpointSecurity` (06:13,
  `logs/uart_20261211-061256.log`).
- **The macOS 27 route on the board (2026-12-18):** the macOS 27 kernel boots on the Pi 5 from the network set and
  its RP1 USB stack finds a USB keyboard and the SSD (`docs/facts.md`, « The macOS 27.2.1 set on the bench unit »);
  since the author wrote the `gpu7c` image on the SSD, the board mounts the macOS 27.2.1 root from it and draws the
  desktop (top of this page). What the board does not have yet: Metal on its GPU (softpipe only), the clock and
  Control Center, the disk icon's image, input from the bench.
- **The image is finished by hand** (`root-mac-v54.img` changed in place), not end to end by the
  recipe `scripts/mkroot-macos.sh`.

## Security debt

The relaxations of the permissive development profile of
[ADR 0019](decisions/0019-permissive-development-profile.md) — implemented from patch 0106 — are
each a row of [`docs/security-debt.md`](security-debt.md), with their state and the test that will
raise them. One is raised (the 0112 entitlements row, removed by patch 0119); the rest are active.

## The freeze and the next route

- **The 13.5 route is frozen now, at its QEMU state** (ADR 0022, accepted 2026-12-13): its last
  state on `main` is tagged `macos-13.5-frozen`; it gets no new features, `main` takes only fixes
  to its documents until the next route replaces it.
- **The next route is macOS 27.2.1 (26B131) on `xnu-12377.121.6`**, on the branch `macos-27` (the
  kernel tree `third_party/xnu` on the branch `darwintv-12377`, cut from the tag `xnu-12377.121.6`); on the
  branch, the macOS kernel variant is the only kernel. ADR 0021's proof-of-concept criteria and
  the publication move to that route. The analysis is
  [the next-route note](research/2026-12-13-next-route-macos-27.md); the first steps are ADR
  0022's Consequences: measure macOS 27's cache, build Apple's `xnu-12377.121.6` without our patches (its VMAPPLE configuration) and count what
  breaks, rebase the patches in three groups, teach `tools.pacstrip.cache` and the prelinker the
  new layouts, boot under QEMU to the shell then to `WindowServer`.

## Read next

1. `NEXT_TASK.md` — the state of the freeze and the next route.
2. `docs/facts.md` — what is known, with sources and confidence.
3. `docs/open-questions.md` — what is not known and how to answer it (Q130 above all).
4. `docs/ai-handoff.md` — how to continue without guessing.
5. `docs/patches.md` — the kernel patch plan.
6. [ADR 0022](decisions/0022-macos-27-on-xnu-12377-on-a-branch.md) and
   [the next-route note](research/2026-12-13-next-route-macos-27.md) — the freeze and the branch.

## Confidence legend

Used in `docs/facts.md` and `docs/open-questions.md`:

- **A — primary source.** Datasheet, DTS line, XNU source, measured on hardware, or a directly
  inspected file (e.g. IPSW central directory).
- **B — strong secondary source.** Documentation, upstream project behavior, or a well-supported
  inference from an A fact.
- **C — unverified assumption.** Must be checked before it is relied on.
