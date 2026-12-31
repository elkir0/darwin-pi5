# darwin-pi5 status

**2026-12-30: the settings stay, a panic leaves a report, and a disk is made without a Mac** (`m27-ssd-26` to `-30`; kernel `w126`, prelink `g1-sb98`, module `u103`, strict profile: the start files of Beta 06). What a Mac keeps in its NVRAM is a file of 32 KB on `BOOT`, read by the loader and written by a driver of ours (patch 0264; after Pectin). A panic's log outlives the watchdog's reset in RAM, and Apple's `DumpPanic` makes its report of it (after Pectin). With two disks of ours, macOS takes the three small volumes of its own (patch 0263; found by Project Malum). The installer opens the restore image, writes the APFS volumes and checks them with no tool of Apple's: a disk made on Debian 13 did its whole first start in the emulator. The board found three faults that the emulator had not: a restart that never ended, the password of the Wi-Fi in clear on `BOOT`, and a power cut after which the board started no more. All three are mended there, the last with the very file that the cut had damaged, then five cuts of five. Four hours of endurance after that: 60 rounds, no crash, no GPU fault, no memory that grows. Not done: two disks at once on a board, a real USB stick written from Linux, a real Windows, a disk of this version's application started on a board.

**2026-12-29, afternoon: the board starts again by itself, and what the neighbours had mended is mended here** (`m27-ssd-22` to `-25`; kernel `w124`, prelink `g1-sb92`, module `u103`, strict profile). A kernel that panics or stops is restarted by the BCM2712's watchdog, fed from the timer interrupt and from a thread (patch 0261). The rights that XNU asks for on a Mac only are asked for here: the clock, a reserved port, another process's CPU limit (patch 0259). The commits of Project Malum and of Pectin since our last reading gave the rest: `ldapur` and `stlur` across 16 bytes (patch 0262), the Wi-Fi's link in DDR50 (10.4 MB/s received where it was 7.2), the texture of a layer that Core Image drew upside down or not at all, the certificate that a wrong clock refuses. On the way: our drivers were compiled for an Apple M1, and the first loop that used its SHA-3 was a panic at each start. All of it is in Beta 05. In the evening: four hours of endurance, three power cuts and four restarts, all good but for one crash that we had missed since 28 December, `mds_stores` while the machine goes down: macOS's own, a Mac has it too (Q198).

**2026-12-29, morning: a disk made by the downloaded application starts the board, and Apple's services act for the user** (`m27-ssd-19` to `-21`; kernel `w121`, prelink `g1-sb88`, module `u101`, strict profile). The application of Beta 03, taken with a browser, made an SSD that did its first start in 58 s, joined the Wi-Fi in WPA3 from the menu and opened Safari, Notes and System Settings. One fault came with it: XNU keeps a rule for Macs that our build left out, so that no daemon could take the user's persona and a helper of Notes ended at each try (patch 0258, Q197). Beta 04 has it mended. Read since: the other rules of a Mac that our build leaves out, 55 of 185 that a program can notice, none of them mended yet. Not done: a real USB stick, a board of 8 or 16 GB, an NVMe disk.

**2026-12-29, night: Beta 03 was pushed until something broke, and what broke is mended** (`m27-ssd-18`; kernel `w120`, prelink `g1-sb87`, module `u101`, strict profile). Memory, disk, Wi-Fi, disk images, killed services and heat found nothing, but `locationd` crashed at 8 starts of 13. The cause was in the kernel, for any program: macOS 27 tells the kernel something new when a thread waits in `dispatch_sync()`, and the published kernel took it for a wake, so that threads went on before their turn or never (patch 0257, Q194). With it mended: six restarts without a crash, four hours of endurance without a crash nor a GPU fault, and three power cuts in the middle of heavy writes, after which the desktop came back alone and every saved file was right. On the way, macOS's own kernel was seen to lose a request for a thread (Q196). Not done: a disk made by the downloaded application started on a board, a real USB stick, a board of 8 or 16 GB.

**2026-12-28, evening: the bench is worked without hands, a core is free again, and disk images open** (`m27-ssd-14`; kernel `w117`, prelink `g1-sb84`, module `u100`; the kernel and the drivers of Beta 02). A keyboard and a pointer come over the serial line (patch 0255, for the bench only), and with them the cause of the core that was busy for half an hour after each Wi-Fi join was found in our own kernel: two file systems had a huge number (patch 0256). FAT and exFAT volumes mount, and `.dmg` files open. Later that evening, after Beta 02: every picture drawn at less than half its size is right, Spotlight's icons first (module `u101`, `m27-ssd-15`, Q191). The installer's `everyday` profile, in which macOS kept the Wi-Fi off, gave its place to `open`: `strict` with System Integrity Protection lifted (`m27-ssd-17`).

**2026-12-27, afternoon: WPA3, scrolling and the icons, on the same disk** (`m27-ssd-07`, `-08`; kernel `w112`, prelink `g1-sb76`, updates `u96` and `u97`). A network of WPA3 alone is joined from macOS's own list at the first try, the chip's firmware doing SAE. System Settings and the Finder died at the first live scroll, for the published kernel refuses AppKit a work interval that Apple's kernel gives: mended (patch 0251), as are the icons of System Settings that had no symbol. Seven system calls of macOS 27 are there (patch 0250): with the work intervals, 77 answers of 79 are a Mac's, the two others on purpose. The disk was updated by its start files alone, the board installing the rest by itself. One board. Not done: a restart on WPA3, `dtvwifi_sae=2`, an update without carrying the disk to a Mac.

**2026-12-27, day: a Raspberry Pi 5 started macOS by itself from a disk of the installer**, a USB SSD, with no network cable: a French desktop 1 min 45 s after the power, the services that rest at rest from the second start, **the Wi-Fi joined from macOS's own menu** (WPA2, 5 GHz) and joined again by itself after a restart, Safari on the web (`m27-ssd-01` to `m27-ssd-06`; kernel `w109`, prelink `g1-sb72`, strict profile, `dtvwifi=2`). On the way: a comment of 98 characters in `config.txt` kept the first disk from starting; a USB disk that was unplugged and came back was written on, which damaged its file system (patch 0249: it now stays away until the next start); a network that is sent as WPA2 and as WPA3 is joined as WPA2. One board, one morning. Not done: a network of WPA3 alone, a whole run of the installer from a restore image, a board with more than 4 GB.

What comes next is in [`NEXT_TASK.md`](https://github.com/elkir0/darwin-pi5/blob/main/NEXT_TASK.md). This page is the log of how
it got there, the latest state first; each entry was true on its date.

**2026-12-27, night: the lot to use is `m27-hw-297`** (kernel `w108`, prelink `g1-sb70`, update `u95`, trust cache `pi92`, the blob `launchd-list`, strict profile; `dtvscreen2=1 dtvwifi=2`). **The services that can do nothing here rest again**: with System Integrity Protection on, launchd forgot at each start what we had asked of them, unseen since the strict profile became the usual one the day before. Our kernel now gives launchd a longer list, in memory (patch 0248): 45 processes and 137 MB less 209 s after the start, and the cores quiet from about 158 s instead of 280 (one start each, `m27-hw-296` and `-297`). **Pi Companion** (`tools/companion`), a small application in English and French, wakes or rests them by groups; it runs on the board, nobody has clicked in it yet, and its restart button was not tried. **A second screen** is driven on the other HDMI port (`m27-hw-291` to `293`); no monitor was plugged there yet. What Pectin did on the 26th for the Wi-Fi and the Bluetooth was read, and what serves us taken: [the note](research/2026-12-27-pectin-and-malum.md). The board is off and the bench removed.

**2026-12-26: the usual start became the strict profile, and the lot to use was `m27-hw-289`** (kernel `w105`, prelink `g1-sb65`, update `u95`, trust cache `pi92`; the author's decision). System Integrity Protection and Apple's AMFI and Sandbox are on: 56 answers of 59 as on a Mac, and Visual Studio Code, Safari, VLC, LibreOffice and Chrome open. **VLC plays films**, H.264 and HEVC, the second through the chip's decoder at about 30 images a second, and with their sound (`m27-hw-289`). **The Wi-Fi joined a real network**, WPA2, in both bands (`m27-hw-287` and `-289`): 10 ms to the router, 31 Mbit/s in 2.4 GHz, and Safari shows a site of the web through it; with our own tool. **macOS's own Wi-Fi menu sees the card** with `dtvwifi=2` (`m27-hw-290`): it is on, and lists the networks around; joining one from there is not tried, so the lot to use keeps `dtvwifi=1`. **The installer** made a whole disk of 58.7 GB in 2 min 14 s with that night's builds, and macOS opens a session from it under QEMU in the strict profile; no Pi has started one yet. The everyday profile (`m27-hw-288`, same kernel) stays for one thing, installing a new driver or program of ours ([how](boot-profiles.md)). **The memory holds**: macOS swaps as on a Mac, encrypted, where a program that took 2 GiB stopped the machine for good; 3 GiB are filled in 10.5 s and applications still open beside it. **Programs that are not Apple's open**: VLC, NotepadNext, LibreOffice, and in the strict profile Visual Studio Code and Google Chrome, with the GPU (WebGL at 60 images a second in Chrome). That profile, with System Integrity Protection on and Apple's own AMFI and Sandbox, is as fast as the everyday one (WebGL 59, a page's animation 58, translucent boxes 40 images a second), gives 56 of the 59 answers of a Mac to `secparity`, and held an hour of endurance (`m27-hw-274`) and 48 minutes more on the last lot, without a fault. **The GPU fills the screen in 20 to 28 % less time**: every pass had run in the V3D's four-sample mode since the first day, found tonight by a counter that gave four times the pixels; under a film the desktop is composed 39 to 46 times a second and not 31 to 38. WebGL 2's occlusion queries answer. The clock is set from the network, by a server that is not Apple's. What Pectin and Project Malum did since the 24th was read, and what serves us taken: [the note](research/2026-12-26-pectin-and-malum.md). Not tried: `pool.ntp.org` itself (the bench has no way to it, a server of ours stood for it), an hour on Wi-Fi, a Bluetooth keyboard or mouse, a disk made by the installer, a board of 8 GB.

**2026-12-24: the lot of that day was `m27-hw-258`** (kernel `w96`, prelink `g1-sb55`, update `u87`, trust cache `pi84`, everyday profile; the strict one is `m27-hw-257`, kernel `w95`). macOS's own **Bluetooth is on** and finds devices, in both profiles (`m27-hw-237`, `-241`); no device was paired yet. **Everything starts sooner**: the kernel 37 s after the power by the bench's network (90 before), the first picture 13 s later (21.5), an application already in memory in 1.1 to 2.5 s (6.2 to 7.6). Safari opens every public site through the relay, but Apple's (`dtvnet_open=2`). **Apple's own USB stack** runs the whole desktop, its root disk included, with `dtvusb=apple sbc=0x800` (`m27-hw-251`, `-259`): not in the everyday profile yet, hubs and other devices are still to be plugged. On the way a fault of ours was found and mended: RP1 could not reach the memory between 2 and 3 GiB (kernel patch 0239). The ground is laid for a board of 8 GB, never tried on one (`docs/hardware/pi5-8gb.md`). `make installer` makes a kit that makes a whole disk from a user's own restore image (`docs/installer-factory.md`); no Pi has started one. The strict profile gives 56 of the 59 answers of a Mac to `secparity`, as before.

**2026-12-23, night: films at the desktop's pace, and a slider for televisions.** The Pi 5's HEVC decoder plays the films of every program that goes through VideoToolbox, bit for bit as the software decoder does (368 images a second in 1080p, 272 in 1080p of 10 bits, 85 in 2160p), in the everyday profile and in the strict one; QuickTime Player opens a film with it too. A 1080p film at 60 images a second in Safari is composed at 54 to 56 images a second where it was 33, with 101 to 146 images dropped of 1,800 where it was 542: a frame is swapped once it is submitted (`dtvmetal_early=1`), the GPU draws beside the copy to the screen (`dtvfbring=2`), a small draw touches only its own tiles, and only what changed of a frame is copied (`dtvfbdamage=1`; 6,358 partial copies compared, none wrong). The shaders' translations are kept on disk: the window server's slow pipelines take 1.4 s at the second start and not 31.3 (`dtvmetal_aircache=1`). SceneKit and SpriteKit draw, Music opens, the wallpaper is whole in the strict profile. The surfaces of a screen recording are drawn into as SkyLight asks (477 cases on the board, none wrong; a recording itself is still to be tried). macOS's Underscan slider shrinks the desktop for a television that crops it (`dtvunderscan=1`, off by default, `m27-hw-216`). The binning of one job beside the render of another is written and right, and gains nothing to see: it stays off. The strict profile held 45 minutes of endurance with no crash (`m27-hw-218`).

**2026-12-22, day: a real Mac's security, on the board.** The session of macOS 27.2.1 opens on the Pi 5 under Apple's six security modules with System Integrity Protection on (`m27-hw-128` to `-132`): of the 59 checks of `tools/bench/secparity`, 56 give what a Mac gives, the three others are names of switches. Safari opens there in 10 to 12 s and WebKit runs in Apple's Sandbox, without WebGL yet (Q188). It is a profile to ask for (`dtvapplesec=255`); the everyday one keeps our stand-ins, and is ready a minute sooner. The endurance of the night went to its end: 8 h 30, 7.4 million GPU jobs, no crash.

**2026-12-22, night: a daily profile, the GPU that no longer waits, the web through a relay.** The GPU's jobs are queued in the kernel and the next image is encoded while the GPU draws the last one (`dtvgpu_queue=1`, `dtvmetal_fence=1`); the GPU itself writes each picture back to its surface (`dtvmetal_gpuout=1`). On the board (`m27-hw-120`): translucent boxes in Safari 20 to 23 images a second (6.5 the evening before), a moved window 49 to 55 on a fresh desktop, 26 to 30 with several glass windows open (44 to 48), Chess 243 and 251 images in 40 s (206 to 234), Grapher's Toroid 4.3 a second (about 1), the CSS animation 43 to 45 (42 to 44), no GPU fault. The window server keeps a part of the GPU for itself, the last change of a window is always shown, and the login window is drawn after the window server has died. Two boot profiles are versioned (`daily`, `minimal`, [`docs/boot-profiles.md`](boot-profiles.md)), and no option names a program any more. Safari shows ten real sites through a relay that refuses everything outside a list ([`docs/web-access.md`](web-access.md)): the network guard stays closed, Apple's names and the home network are refused, three bad certificates too. **Browsing freely is not safe**: no Sandbox and no AMFI enforcement stand around WebKit. Used without a pause by the endurance script (applications, Grapher, WebGL, two sites, sound), the `daily` profile had held 3 h 10 when it was read, with no crash and no GPU fault, and was still running (`m27-hw-122`). A read of the root disk stayed once without an answer; it is now recovered and tried again (patch 0209), which the board has not had to show yet. Still wrong: an icon that macOS has to compose anew comes out as noise or an empty grid (the cached ones are right), `locationd` crashes once in about one boot in three and is started again, and the login window's background is green after the window server's death.

**2026-12-21, night: sound by DMA with a volume that acts, six resolutions, Grapher, and Safari's animations from the start.** The audio DMA's request line is 13 on the bench's D0 stepping, not the C1's 17; Core Audio's frames now go through its ring, 47,975 a second recorded, none lost, and the volume and the mute act (`m27-hw-103`, `-109`). With `dtvfbmodes=1` macOS draws in six sizes, from 1024x768 to 1920x1080, scaled by the HVS on an unchanged signal (`m27-hw-109` to `-112`). A variant of CoreAnimation's shader is made by partial evaluation, in 1 to 16 ms instead of about 50, and the browser benchmark's CSS animation runs at 42 to 44 images a second in a new Safari, where it ran at about 1 (`m27-hw-113`). OpenGL draws in a window, and Grapher shows its 3D and 2D documents (`m27-hw-112`); before its last corrections it took every GPU handle and the window server down, three times. The sound, the sizes and OpenGL are off in the reference line.

**2026-12-21, afternoon and evening: WebGL draws in Safari, the monitor's EDID is read, FJCVTZS in the vector, Core Image and OpenGL on the GPU, and applications play on HDMI.** WebKit's GPU process asks our device `supportsFamily` 2002 (MTLGPUFamilyMac2), and ANGLE takes its Metal backend on macOS only from a device that answers yes; `dtvmetal_mac2=` answers yes for the programs it names, and a view now writes back through the texture it views, so a known scene draws in WebGL 1 and 2 in Safari, 9 of 9 pixels read back right, a rotating triangle at 58.5 images a second for 60 s with no context lost (`2a7f2b6`, `m27-hw-90`). The firmware refuses GET_EDID_BLOCK, the per-display tag answers on display 7 (HDMI1), and the monitor is the PiKVM's capture dongle, « HDMI TO USB », preferred 1920x1080 at 60 Hz (`DtvEdid`, `dtvedid=1`, `ae5bf87`, `m27-hw-91`). FJCVTZS is computed in the EL0 synchronous vector itself (patch 0200, `dtvjscvt_fast=1`): 117 ns each instead of about 230, 2,000,058 of 2,000,058 right, and Safari's integer test 6,806 → 3,357 ms (`m27-hw-92`). Behind `dtvmetal_ci=` the plug-in answers a `[[stitchable]]` function's arguments and return type from its AIR, the device's compiler being nil, and Core Image stitches its program and runs it on the V3D, the probe's pixel 8 34 81 255 as on an M4, Preview showing a PNG and a HEIC; behind `dtvgl=1` Apple's GLCoreIR records are converted on the board by Apple's own converter and a CGL context draws its triangle, but a program that touches OpenGL must be named in `dtvmetal_apple5=` (`15894dc`, `m27-hw-94`). `DtvHdmiAudio` (`dtvhdmiaudio=1|2`) finds the picture on HDMI1 and programs MAI, InfoFrame, N/CTS and DMA40 channel 10 on DREQ 17, but the DMA waits on a DREQ that never comes (`m27-hw-93`, `-94`); the MAI itself consumes, and fed by the processor it gave the first sound (`m27-hw-95`, `-96`). With `dtvhdmiaudio=3` a kernel thread feeds it from the ring of a Core Audio plug-in, "Raspberry Pi HDMI" (`tools/audio/hdmi`): a 1 kHz tone played by `afplay` is recorded whole by the PiKVM's capture dongle, -23.0 dBFS RMS as expected, alone and with Chess open (`843c713`, `m27-hw-101`). Between the two, the desktop held three hours of applications and Safari with WebGL on, 60 rounds, with no crash, panic or GPU fault (`m27-hw-97`).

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

**Snapshot:** 2026-12-22 · **Phase:** pre-alpha · **The route:** macOS 27.2.1 on `xnu-12377.121.6` (branch
`macos-27`), on the board since 2026-12-18; device by device, [the board today](#the-board-today-2026-12-22). The 13.5
route is frozen at its QEMU state (tag `macos-13.5-frozen`,
[ADR 0022](decisions/0022-macos-27-on-xnu-12377-on-a-branch.md)).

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

## The board today (2026-12-27)

On the bench unit (Pi 5 Model B, 4 GB, rev `c04171`), macOS 27.2.1 from a USB SSD with the `daily` profile
([`docs/boot-profiles.md`](boot-profiles.md)): each driver of ours is behind a boot argument, off without it (`kexts/README.md`). Every row was measured on the board and
written in `HIL_JOURNAL.md`, unless it says otherwise.

| Device | State | Runs |
|---|---|---|
| Processor, four Cortex-A76 | the four cores; 1,500 to 2,400 MHz with a governor and an 80 °C guard (`dtvclock=3`), 68.0 °C at most under 90 s on four cores; what this core lacks (PAC, FJCVTZS, FRINT32Z) is emulated: about 14,100 traps a second, 0.3 % of one core | `m27-hw-65`, `-66`, `-69`, `-87` |
| Memory | 4 GB, the only size tried | the bench unit |
| GPU, V3D 7.1 | Metal through Mesa's `v3d` for WindowServer and every application, none being named (`dtvmetal_auto=31`); it executes at 1,150 MHz while it works, from a queue in the kernel (`dtvgpu_queue=1`); compute behind `dtvgpu_csd=1`; WebGL draws in Safari, Core Image runs and OpenGL draws in a window, Grapher's 3D included (`dtvgl=1`) | `m27-hw-49`, `-76`, `-80` to `-94`, `-112`, `-120`, `-122` |
| Display (HVS, HDMI) | macOS draws 1920x1080 in the firmware's framebuffer (one display, 32 bits, pitch 7680); each frame copied by the TFU into one of three buffers of ours, which the HVS takes at its next frame (`dtvfbring=1`); smaller resolutions, from 1024x768 to 1600x900, scaled by the HVS on the same signal (`dtvfbmodes=1`); the monitor's EDID is read (`dtvedid=1`): the PiKVM's capture dongle on HDMI1, preferred 1920x1080 at 60 Hz | `m27-hw-75`, `-88`, `-91`, `-110`, `-112` |
| USB on RP1 | the kernel's own stack: a keyboard and a mouse (HID) and the SuperSpeed SSD the system runs from; no other class. Apple's own USB stack ran the whole desktop too, behind `dtvusb=apple` (`m27-hw-251`, `-259`), without hubs or other devices yet | `m27-hw-12b` |
| Ethernet (RP1's GEM) | DHCP, 220 pings of 220 (`dtveth=1`), kept on the local network by the guard | `m27-hw-12b` |
| Wi-Fi (CYW43455) | a WPA2 or WPA3 network is joined from macOS's own menu (`dtvwifi=2`, in the profiles), and again by macOS alone after a restart, and held for 55 minutes until the shutdown; Safari on the web through a home router; with our own tool, 10 ms to the router and 31 Mbit/s in 2.4 GHz | `m27-hw-287`, `-289`, `m27-ssd-05`, `-06`, `-08`, `-09` |
| NVMe (PCIe 1) | 68 MiB written and read back under QEMU; on the board the connector is empty, no disk tried | `m27-nvme-01` (QEMU), `m27-hw-12` |
| Fan, power button, sensors | the fan driven, the button heard by macOS, temperature and fan speed where a Mac's tools read them (`dtvsmc=1`) | `m27-hw-12b`, `-58` |
| Real-time clock (PMIC) | read (`dtvrtc=1`); its rate-limited write was never tried on the board; the clock is set by a time server once there is a network (`m27-ssd-05`) | `m27-hw-1` |
| Sound | applications play on HDMI1 through Core Audio, 48 kHz stereo, by DMA, and the volume acts (`DtvHdmiAudio`, `dtvhdmiaudio=3`, and the plug-in `tools/audio/hdmi`), heard only by the PiKVM's capture dongle; HDMI is the output when the screen says it has sound, a null device otherwise (`DtvNullAudio`) | `m27-hw-67`, `-101`, `-109`, `-122` |
| HEVC decoder | films decoded by the chip for every program that plays through VideoToolbox, Safari included (`dtvhevc=1`, in `daily`): bit for bit the software decoder's pictures, 368 a second in 1920x1080, 85 in 3840x2160; in the strict profile too | `m27-hw-184`, `-187`, `-195` |
| Bluetooth | on in macOS, with its switch in System Settings (`dtvbt=1`, in `daily`); a speaker paired there and heard, and Apple's Magic Mouse used (2026-12-27); a keyboard and a headset's microphone not tried (`docs/research/2026-12-24-bluetooth.md`) | `m27-hw-235`, `-237`, `-289` |
| Not driven | the 40-pin header (GPIO, I2C, SPI); the camera and display connectors; the card reader (a root on the 13.5 route, 2026-12-11, not used by this one). The system never sleeps: the recipe sets `--sleep-disabled`, as the closure has no `IOCPU` to halt | — |

What does not work yet above the devices:

- **The web:** every public site opens since 2026-12-24 but Apple's, which are refused (`docs/web-access.md`); the
  everyday profile has no Sandbox around it, the strict one has. A CSS animation of 24 boxes runs at 43 to 45
  images a second, at 21 to 23 when the boxes are translucent (`m27-hw-122`); JavaScript's integer test takes 3,357 ms
  (`m27-hw-92`), where its floats and sort take about 250 ms.
- **Applications that fail in small ways:** Grapher's heaviest document tried draws at 4.3 images a second
  (`m27-hw-120`); QuickTime Player opened alone shows no window (`m27-hw-85`); Maps draws without maps (`m27-hw-62`).
- **Sound on HDMI, in part:** 48 kHz stereo only; not tried on a television.
- **Speed:** the kernel starts 37 s after the power by the bench's network and shows its first picture 13 s later; an
  application opens in 1 to 2.5 s when it is in memory, 3.5 to 4.5 s from the disk, Safari in 2 and 7 to 10
  (`m27-hw-233`, `-234`). The first start with a new Metal module spends tens of seconds compiling shaders.
- **Installing it:** a kit (`make installer`) makes a whole disk from Apple's restore image, and such a disk starts a Pi 5 by itself, up to the
  login window (`m27-ssd-11`). An application with a window does the same (`tools/window`): it wrote a USB SSD, and the Pi 5 started from it (`m27-ssd-12`); the one of the release page too, with its first start's settings (`m27-ssd-13`).
- **Time:** three hours of applications and Safari with WebGL held (`m27-hw-97`, then 3 h 10 of the `daily` profile when
  it was read, still running, `m27-hw-122`), never a whole night.

## Security debt

The relaxations of the permissive development profile of
[ADR 0019](decisions/0019-permissive-development-profile.md) — implemented from patch 0106 — are
each a row of [`docs/security-debt.md`](security-debt.md), with their state and the test that will
raise them. One is raised (the 0112 entitlements row, removed by patch 0119); the rest are active.

## The two routes

- **The 13.5 route is frozen at its QEMU state** (ADR 0022, accepted 2026-12-13): its last state is tagged
  `macos-13.5-frozen`, and it gets no new features.
- **The macOS 27.2.1 (26B131) route on `xnu-12377.121.6` is the project's route**, on the branch `macos-27` (the kernel
  tree `third_party/xnu` on the branch `darwintv-12377`, cut from the tag `xnu-12377.121.6`); the macOS kernel variant is
  its only kernel. The first steps of ADR 0022's Consequences are behind it: under QEMU the shell, then `WindowServer`'s
  first frames (2026-12-14) and the first desktop (2026-12-17); on the board the desktop (2026-12-18), drawn by its GPU
  from the same afternoon. The analysis that chose it is
  [the next-route note](research/2026-12-13-next-route-macos-27.md); what comes next is
  [`ROADMAP.md`](https://github.com/elkir0/darwin-pi5/blob/main/ROADMAP.md).

## Read next

1. `ROADMAP.md`, then `NEXT_TASK.md` — what comes next, and the exact state of the last session.
2. `docs/facts.md` — what is known, with sources and confidence.
3. `docs/open-questions.md` — what is not known and how to answer it.
4. `docs/ai-handoff.md` — how to continue without guessing.
5. `docs/patches.md` — the kernel patch plan.
6. [ADR 0022](decisions/0022-macos-27-on-xnu-12377-on-a-branch.md) and
   [the next-route note](research/2026-12-13-next-route-macos-27.md) — the freeze and the branch.
7. `HIL_JOURNAL.md` — every run on the board, failures included.

## Confidence legend

Used in `docs/facts.md` and `docs/open-questions.md`:

- **A — primary source.** Datasheet, DTS line, XNU source, measured on hardware, or a directly
  inspected file (e.g. IPSW central directory).
- **B — strong secondary source.** Documentation, upstream project behavior, or a well-supported
  inference from an A fact.
- **C — unverified assumption.** Must be checked before it is relied on.
