# Changelog

All notable changes to this project are documented here.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Beta 07

Nothing changes on the Pi: the kernel, the drivers, the loader and the GPU module are those of Beta 06.

- **Added:** an application for Windows 10 and 11 (64-bit Intel or AMD), with the same window as on a Mac and nothing to install: `darwin-pi5-Installer-windows.zip` (`tools/window/windows`, C# on .NET Framework 4.8 and WebView2; `scripts/build-installer-exe.sh`; `docs/install.md`, "On a Windows PC"). Its engine ends with its window, whatever ends the window.
- **Fixed:** the installer's code for Windows, written for Beta 06 without one, could not make a disk on a real Windows: libcrypto was looked for in the wrong folder, the empty parts of a disk image were written out (tens of GB), and the list of the time zones was empty. It finds a work folder with enough room by itself, and never offers the drive that holds it (`tools/installer/hosts/windows.py`, `common.py`, `crypto.py`, `zones.py`).
- **Fixed:** on Windows, no program or setting that another one left in the environment is taken by the installer, which runs there as an administrator (`media.py`, `EngineLink.cs`).
- **Fixed:** in the window, a question asked to an engine that has just ended waited for ever; it is now answered with the reason (`tools/window/ui/bridge.js`).
- **Fixed:** on a Mac that is very busy, the installer could stop just after it opened an image, for `diskutil` did not list it yet: it is asked again for a few seconds (`tools/installer/diskimage.py`).
- **Fixed:** a key of a restore image given in a text file was refused before Python 3.14 (`tools/installer/aea.py`); the installer itself never reads one.
- **Added:** a page and a test for any Mac about a fault of macOS's own kernel, which our kernel does not have since patch 0257 (`docs/articles/a-pi-found-a-bug-in-macos.md`, `tests/mac/try.sh`, Q196).

### Beta 06

- **Fixed:** two disks of ours on one machine could stop the start with a panic ("boot task failure: mount-phase-1"): each was a copy of Apple's image, with the UUID of its container and of its System volume, and the Pi finds its system by the second. The installer gives each disk two of its own. Disks made with Beta 05 or before keep Apple's: connect one of them at a time, or one beside a newer disk (`tools/installer/apfs.py`, after Pectin's 3fe0705b; tried with two disks in the emulator).
- **Fixed:** with two disks of ours on one board, macOS could mount and write three small volumes (xART, iSCPreboot, Hardware) of the disk that it had not started from: 3 starts in 4 in the emulator, none in 4 now (kernel patch 0263; found by Project Malum, 88db789).
- **Added:** the settings that a Mac keeps in its NVRAM (Lockdown Mode, what `nvram` sets) are there after a restart: a file of 32 KB on `BOOT`, `nvram.bin`, which macOS writes and the firmware loads (`DtvNvram`, `bootloader/src/nvram.c`, kernel patch 0264, `docs/boot-flow.md`; the design is Pectin's 9648529). They were lost at each restart. What could change the next start (`boot-args`, `csr-active-config` and seven more names) is never stored, nor are the secrets that macOS puts there, the password of the Wi-Fi first. On the board: `m27-ssd-27`, and five power cuts of five in the middle of a save, `m27-ssd-29`.
- **Added:** a report of a panic of the kernel is in `/Library/Logs/DiagnosticReports` after the restart, as on a Mac; it was on the serial port only (`DtvPanicLog`, `bootloader/src/paniclog.c`, `docs/install.md`, "After a crash"; after Pectin's ddc8073). It stays on the disk: nothing sends it. On the board: `m27-ssd-27`.
- **Added:** the installer makes a disk on Linux and on Windows too, with no tool of Apple's: it opens the restore image, writes the APFS volumes and checks them itself (`tools/installer/hosts`, `aea.py`, `apfswrite`). On a Mac it goes on with Apple's own tools. A disk made on Debian 13 did its first start in the emulator; not tried with a real stick, nor on a real Windows (`docs/install.md`).

### Beta 05

- **Added:** the board starts again by itself when the kernel stops: 15 seconds after a panic or a core that is stuck, 2 minutes and 15 seconds when no thread of the kernel runs any more. It stood still until somebody cut the power (`dtvwatchdog=15`, kernel patch 0261, `kexts/README.md`; after Pectin and Project Malum). On the board: `m27-ssd-23`.
- **Security:** any program could set the clock, take a reserved port of one address, and change the CPU limit of another process of the same user: XNU asks for a right there on a Mac only, and our kernel is compiled as an embedded one (patch 0259, `tests/guest/mac_rights_guest.c`, compared with a Mac).
- **Fixed:** an ordinary program was refused the memory pressure that a Mac tells everybody (patch 0259); a command line of more than 256 KiB was refused, where a Mac takes 1 MiB; programs of two signing teams could not share a named semaphore (patch 0260).
- **Changed:** the Wi-Fi receives 45 % faster: 10.4 MB/s where it was 7.2, on the bench's 5 GHz network; what it sends stays at 9.9. The link to the radio runs in DDR50, tested with patterns at each start, and goes back to its earlier speed at the first fault (`dtvwifi_ddr=0` keeps it there; `kexts/README.md`; after Project Malum). On the board: `m27-ssd-24`.
- **Fixed:** our drivers were compiled for an Apple M1, clang's default, whose SHA-3 instructions the Raspberry's processor has not: nothing published used one, and the first loop that did was a panic (`-mcpu=cortex-a76`, `scripts/build-kext.sh`).
- **Fixed:** Photo Booth's live picture was upside down, and Core Image drew nothing at all into some windows' textures: a texture now says that it belongs to a layer, and one that was asked for with no usage says that it may do anything, as a Mac's do (`tests/guest/drawable_guest.m`, compared with a Mac; the first after Pectin's 623e4d1). Not seen with a camera on the board yet.
- **Fixed:** `ldapur` and `stlur` across 16 aligned bytes, which end a program on a Mac (SIGBUS), were done byte by byte, and the program's mistake was hidden (patch 0262, `tests/guest/isa_guest.c`; after Project Malum's 4797c0e).
- **Fixed:** the installer said "this step needs the network" when the certificate of Apple's server was refused. It names the likely cause, a clock of the Mac that is wrong, and where to set it (after Project Malum's a4e971b).

### Beta 04

- **Fixed:** the helper of Notes for Spotlight ended at each try on a new account, and Apple's daemons could not act for the user where macOS wants it: a rule that XNU keeps for a Mac was not in our kernel (patch 0258, `tests/test_mac_rules.py`, Q197). On the board: `m27-ssd-20`.
- **Fixed:** the installer's window could lose its engine when an installation that did not answer was stopped: the engine kills it at each turn of its loop, macOS refuses the second signal to a process that is ending, and that refusal ended the engine before it had detached what was left (`tools/installer/service.py`). Seen on a slow machine of GitHub's; never by a user that we know of.

### Beta 03

- **Fixed:** a thread that waited in `dispatch_sync()` could go on before its turn, wait for ever, or end its program, from two threads of different priorities on: the libdispatch of macOS 27 gives the kernel a guess of who runs a queue, and the published kernel took it for a wake (patch 0257, `tests/guest/wait_owner_guest.c`, compared with a Mac). `locationd` ended so at more than half of the starts. On the board: `m27-ssd-18`.
- **Fixed:** a new disk could do its first start's work again at each start: macOS takes the console from the job when the login window comes, and words that could not be written counted as a refusal (`firstboot.sh`, `rest-services.sh`, `quiet-services.sh`). Seen in the emulator, where the login window comes first; a slow drive could show it.
- **Changed:** the installer's second way to start is `open` and no longer `everyday`: Apple's protections as in `strict`, with System Integrity Protection lifted, for who adds something among the system's files. In `everyday` stand-ins answered for Apple's Sandbox and AMFI: macOS kept the Wi-Fi off, and made folders that `strict` refused to their own programs. On the board: `m27-ssd-17`.
- **Fixed:** every picture drawn at less than half its size could be noise or nothing, some of Spotlight's icons first: the device said yes to a question of QuartzCore's that Apple's devices answer with no (`supportsBufferlessClientStorageTexture`, Q191). On the board: `m27-ssd-15`.
- **Fixed:** a texture over a buffer that is asked for with mipmap levels has them made from its first.
- **Fixed:** an encoder keeps the pipeline, the textures, the samplers and the buffers that it is given, as Metal says; a program that let go of one before the draw could end there (`tests/metal_device_host.m`).
- **Fixed:** `vaults.sh` left an account's folder of temporary files that macOS had made in the everyday profile: in the strict one, `dmd`, `ScreenTimeAgent` and `UsageTrackingAgent` then ended at each start, for ever. An account made in the strict profile, which is what the installer does when nothing is said, never had this. On the board: `m27-ssd-16`.

### Beta 02

- **Fixed:** wrong colours and black areas where a shader takes the power of a negative number, makes a small integer of a float that is too large for it, packs or unpacks sRGB colours itself, samples outside a texture with an opaque border, or is compiled for safe math (`tools/gpu/air`, `tests/test_air_values.py`, `tests/test_air_border.py`; after Project Malum `430923f9`, `69c31eeb`, `8011f6c`, `851e1f4`, `54ae145d`; the values are an M4's). The module runs on the board (`m27-ssd-14`); these cases were not looked at there one by one.
- **Fixed:** with a drive of darwin-pi5 on the Mac, the installer could give a new disk the identifiers of the other one: `diskutil apfs list` mixes two containers that both come from Apple's image. Each volume is asked for its own, and the image is compared before it is given out (`tools/installer/diskimage.py`, `rootfs.py`). Seen in what `diskutil` said, never in a disk.
- **Fixed:** the installer refused the disk that macOS starts from, and not another one that the running macOS uses: a drive with its Preboot, its data or its keys, or with the home folder, was offered (`tools/installer/drives.py`; after Project Malum `fcf755bf`).
- **Fixed:** nothing was drawn while a compute kernel was being translated, a second and more for a large one: the translation held the lock of the one graphics context (`tools/gpu/metal/DtvMetalDevice.m`, `tests/metal_device_host.m`; after Pectin `5f9ffca`).
- **Fixed:** AppKit could abort an application of before 2025 at its first live scroll: its monitor asks for the start of each frame of a work interval, which the published kernel refuses (`work_interval_ctl` 6, 7 and 8, patch 0254). Found by willmcginnis (issue 10); never met here. An application built for macOS 14 scrolls on the board (`m27-ssd-14`).
- **Fixed:** the close-on-fork mark of a guarded descriptor could not be taken off, whatever the guard; macOS keeps it for `GUARD_CLOSE` only (patch 0254, issue 10).
- **Added:** `F_RDADVISEV`, macOS 27's `F_RDADVISE` for several ranges (patch 0254, issue 10).
- **Fixed:** a core was busy for half an hour after each Wi-Fi join, and a FAT volume was never mounted: two file systems of our kernel had a huge number, and a program that asks for one by its name asks for every number below (patch 0256, `tests/guest/vfs_names_guest.c`). On the board: `m27-ssd-14`.
- **Fixed:** disk images (`.dmg`) did not open: Apple's DiskImages kexts were not in the prelink. They are, with those of ISO and UDF discs and of `tmpfs` (`configs/installer/prelink.json`). FAT32, exFAT, APFS, HFS+ and compressed images on the board: `m27-ssd-14`.
- **Fixed:** a Metal heap did not give back the space of a resource that was made aliasable, and refused the next ones: SwiftUI's drawing does it for every picture (`tools/gpu/metal/DtvMetalDevice.m`, `tests/metal_device_host.m`, compared with a Mac).
- **Added:** a keyboard and a pointer for the bench over the serial line, off by default (`dtvhidserial=1`, patch 0255, `hil hid`). On the board: `m27-ssd-14`.

### Beta 01, the first version to download

- **Added:** the installer's kit is given, made in the public checkout (`docs/install.md`). The whole way was gone once as a stranger goes it: Apple's restore image taken from Apple (25.6 GB, stopped on purpose and gone on with), opened and checked, and a disk of 58.7 GB made in 137 s, right for our reading and for Apple's `fsck`.
- **Added:** **darwin-pi5 Installer, an application for the Mac** (`tools/window`): the drive, the account, the language and the options chosen in a window, in English or French. Its engine is the command line's own code (`tools/installer/service.py`), its Python is inside. macOS asks for the administrator's password itself (`authopen`): the application never sees it. A whole installation into a file was made through its engine in 124 s; then it wrote a USB SSD, and a Pi 5 started from it (`m27-ssd-12`).
- **Added:** the kit has Mesa's notices, from the files that are compiled (`scripts/mesa-notices.py`).
- **Added:** `image --second-screen`, for who has two monitors: the driver of the other HDMI port was in no disk of the installer.
- **Fixed:** a USB disk next to a keyboard on one of the Pi's two USB controllers was found, lost and never found again: no start (`dtv_xhci.c`, patch 0253). On the board: `m27-ssd-12`.
- **Fixed:** the picture behind the login window was green: a threadgroup buffer that a kernel no longer touches needs no length (`tools/gpu/air/air_metal.c`, `tests/test_air_threadgroup_unused.py`). On the board: `m27-ssd-12`.
- **Fixed:** the login window of a new disk's first start showed California's hour: the installer writes the time zone's link itself, `firstboot.sh` came too late for it (`tools/installer/rootfs.py`).
- **Fixed:** a disk made from a downloaded kit or application never ran its first start's script: no time server, no name, no time zone, no service at rest. macOS marks each file of a download, `copyfile(3)` carries the mark over, and launchd refuses a job whose file has it (`tools/installer/filetree.py`, `tests/test_installer_filetree.py`; found by `m27-ssd-12`). On the board: `m27-ssd-13`.
- **Fixed:** another disk that was ejected during an installation stopped it (`KeyError: 'PhysicalStores'`, `tools/installer/diskimage.py`).
- **Added:** "About This Mac" shows the board: a type of ours whose tag is the machine's model, with a drawing of our own (`tools/board-types`), as Pectin does. On the board: `m27-ssd-12`.
- **Fixed:** the chip's answer to a Bluetooth cancel that macOS never sent, and the failed connection after it, are kept from macOS: `bluetoothd` restarted on them, and could lose the pairing it was saving (`dtv_bt.c`, after Pectin's `a1ce291`). Tried without the board so far.
- **Fixed:** WPA2's message 2 repeats the RSN element that the chip's firmware really sent, read back from it, when it is ours but for the capabilities: some routers refuse another one, and the user reads "wrong password" (`station_confirm_rsn()`, after Pectin's `dbb7979`). Tried without the board so far.
- **Fixed:** the SDIO host's command and data lines are reset after a command or a transfer that failed, as Project Malum does; the next command could find them busy. Tried without the board so far.
- **Changed:** the keyboard that the installer offers goes with the language.
- **Changed:** the bench's console recorder never keeps what a keyboard types (`hil_tools/hilkit/uart.py`): the kernels before patch 0252 say some of it.

### Scrolling, WPA3, and the icons of System Settings (2026-12-27)

- **Added:** WPA3 networks, by the Wi-Fi chip's own firmware (`dtvwifi_sae`, `kexts/README.md`): macOS is told that the card has SAE, and gives it the password. When it fails twice under a name that WPA2 has too, WPA2 has its place back. **On the board a network of WPA3 alone was joined from macOS's own list at the first try, in 0.6 s** (`m27-ssd-08`).
- **Fixed:** most icons of System Settings had their colour and no symbol: the kernels by which CoreImage scales a small picture were refused, for they are built on a function that returns a struct with a pointer (Q190). Seen right on the board (`m27-ssd-07`).
- **Changed:** a compute pipeline that is refused says so in the log.
- **Fixed:** an application died at its first live scroll, System Settings and the Finder among them: AppKit asks the kernel for a work interval, and the published kernel wants an entitlement for it that no application has. Apple's own kernel does not; ours no longer does either (kernel patch 0251, `tests/guest/work_interval_guest.c`). Seen on the board (`m27-ssd-08`).
- **Added:** seven system calls that macOS 27 has and the published kernel has not: `pipe2`, `dup3`, `getumask`, `fsctlat`, `guarded_ftruncate_np`, and `aio_readv` and `aio_writev`, which answer that they are not supported; and the close-on-fork mark of `fcntl(2)` (kernel patch 0250, after UniXNU's; `tests/guest/new_syscalls_guest.c`).

### A disk of the installer starts a Raspberry Pi 5 (2026-12-27)

- **Added:** a board started from a disk of the installer for the first time, without a network cable: the desktop in 1 min 45 s, macOS's Wi-Fi, Safari (`m27-ssd-01` to `m27-ssd-06`).
- **Changed:** `dtvwifi=2` is in the profiles: the Wi-Fi card is a Mac's own for macOS, joined from its menu, and joined again after a restart.
- **Fixed:** `config.txt` of the installer had a comment of 98 characters, after which the firmware skips a line: no kernel was loaded. The installer now refuses a line over 80.
- **Fixed:** a USB disk that was unplugged and plugged again was written on as if nothing were lost, which can damage its file system. It now stays away until the next start, as on a Mac (kernel patch 0249).
- **Fixed:** a network sent as WPA2 and as WPA3 is shown to macOS as WPA2, the one the driver has; one of WPA3 alone is not shown.
- **Security:** the USB keyboard's driver wrote the first eight reports after each start, what was typed, in the kernel's log and on the serial port. It no longer writes any. The kernel's own USB driver wrote one more now and then, the 1st, 10th, 100th and so on of each device; it writes their length only (kernel patch 0252).
- **Fixed:** the tests no longer take the GPU, the video decoder and the pace of a virtual Mac for a reference (GitHub's Actions).

### Services that rest, an application for them, and a second screen (2026-12-27)

- **Added:** **Pi Companion** (`tools/companion`), a small application in English and French: it wakes the forty services of macOS that darwin-pi5 puts to rest, or puts them back, by groups, in two clicks and a restart.
- **Fixed:** with System Integrity Protection on, launchd forgot at each start what `rest-services.sh` and `quiet-services.sh` had asked: Apple's list of the services that may be disabled has none of them. The payload now carries a longer list, which our kernel gives launchd in memory (kernel patch 0248, `tools/launchdlist.py`). On the board 45 processes and 137 MB less, and the processor quiet about two minutes sooner after a start (`m27-hw-297`, measured once).
- **Changed:** the services are in one list, `tools/guest-update/services.tsv`, by group; `rest-services.sh` takes a group.
- **Added:** a second screen on the other HDMI port (`dtvscreen2=1`, `DtvScreen`), lit on the board with no monitor on it; a real one is to be tried (kernel patches 0246 and 0247).
- **Added:** hidden Wi-Fi networks, a Wi-Fi card started again when its firmware halts, the frames sent to a group; Bluetooth packets kept whole when the port closes; the Ethernet PHY of a Compute Module 5; all after Pectin and Project Malum (`docs/research/2026-12-27-pectin-and-malum.md`).
- **Fixed:** the loader no longer waits for ever for a UART that the firmware left alone; the installer asks a mistyped password again, before its long steps, and names the program that keeps a drive busy.

### The protected start is the usual one (2026-12-26)

- **Changed:** a lot of the bench boots the strict profile by default (`configs/macos-27/profiles/strict.conf`, `m27-hw-281`): Apple's own AMFI, Sandbox, Quarantine, EndpointSecurity and AppleSystemPolicy, with System Integrity Protection on. The everyday profile (`daily.conf`) stays, to install a new driver or program of ours, which System Integrity Protection refuses otherwise ([how](docs/boot-profiles.md)). The installer takes the same `strict.conf` and keeps *everyday* as its default until a disk made by it has started on a Pi.
- **Added:** `without NAME` in a boot profile leaves out an argument of the included one (`tools/bootline.py`).
- **Fixed:** VLC died each time it started a film: Apple's converter has every `texture2D()` of an OpenGL program read a float at byte -1 of its uniforms, and V3D's compiler, given a word off its place, split it without end and wrote over its own stack. Such a word ends in a half and a byte (`tools/gpu/mesa-patches/0032`), and what is read in front of a constant buffer is 0. Its picture was then black: a pass of macOS's OpenGL is clipped from z = -w, which our driver did not know (`openGLModeEnabled`). VLC now shows H.264 films, and HEVC ones without the chip's decoder; through that decoder it was green, for our translator took for 0 an argument's index that is an expression of function constants (VideoToolbox's transfer), then stayed on the film's first image, for a loop over a shader's private memory took the GPU nearly 2 s for every 2 s of film. Such loops are unrolled (`unroll_private_loops`, `tools/gpu/air`), and the film goes at about 30 images a second (`m27-hw-289`).
- **Fixed:** the Wi-Fi took 186 ms to answer on the first real network that it joined (`m27-hw-287`): the card's interrupt was never let through by its host (the signal enable was missing), and the driver's thread slept between taking frames in and handing them over. It takes 10 ms on average now, and 50 MB came at 31 Mbit/s in 2.4 GHz (`m27-hw-289`).
- **Added:** `dtvwifi=2`: the Wi-Fi card as a Mac's own, for macOS's Wi-Fi menu, `airportd` and System Settings (`DtvAir*`, `dtv_wcl.c`), after Pectin's work on the same build of macOS. On the board macOS says that the Wi-Fi is on and lists the networks around (`m27-hw-290`); joining one from the menu is not tried yet, and `dtvwifi=1` stays the usual one.
- **Changed:** the network guard is one piece of code for both forms of the Wi-Fi card (`DtvWiFiGuard.h`).
- **Added:** `dtv-wifi status` counts the card's interrupts, the wakes of the driver, the frames and those that came late.
- **Fixed:** the tests of an 8 GB board skip where the kernel's sources are not fetched (`tests/test_ram8.py`), and the links of `STATUS.md` lead somewhere in the documentation too.

### The night of 2026-12-25: memory, programs that are not Apple's, the clock

- **Fixed:** the machine stopped for good once about 2 GiB of a 4 GiB board were in use. macOS now swaps as on a Mac, to encrypted files of 1 GiB on the VM volume (kernel patches 0242 and 0245; `vm_compressor=32` goes back). 3 GiB are filled in 10.5 s, and Calculator opens in 10 s beside the program that holds them. With the swap full, the program that asked for 10 GiB is killed and the machine goes on (`m27-hw-275`).
- **Fixed:** programs that bring their own libraries died at their start in the everyday profile: dyld's question to AMFI had no answer. It is answered as on a Mac (kernel patch 0244). VLC, NotepadNext and LibreOffice open in both profiles; Visual Studio Code in the strict one alone (`m27-hw-272`).
- **Added:** System V semaphores, messages and shared memory, `sendfile`, `searchfs` and union mounts in the kernel's configuration, as on a Mac (0245). Qt's programs need the first.
- **Fixed:** a Metal program that enqueues command buffers and commits them in another order had them run in the order of their commit. Swift's `await commandBuffer.completed()` no longer stops a program, and `MTLPipelineOptionFailOnBinaryArchiveMiss` is honoured (`tools/gpu/metal`).
- **Fixed:** every pass of the GPU ran in the V3D's four-sample mode, though its pictures have one sample a pixel: our library said « 1 sample » to Mesa, whose v3d driver takes any number but 0 for multisampling. Full-screen layers now take 28 % less time and pictures 20 % less (`m27-hw-277` against `-275`), with 135 supertiles a frame in place of 240. A film of 60 images a second under Safari's glass toolbar has the desktop composed 39 to 46 times a second and not 31 to 38, and loses 287 to 393 of its 1,800 images and not 459 to 522. Found by the pixel counter below, which gave four times the pixels.
- **Fixed:** Chromium's programs (Chrome, Visual Studio Code) drew without the GPU: their sandbox hides `kern.bootargs`, where the Metal driver reads its options, so ANGLE was told no. The driver then takes the everyday profile's (`tools/gpu/metal/boot_args.h`). In Chrome WebGL goes at 60 images a second, where there was none, and a film of 1080p30 takes 20 % of the processor and not 49; a page full of animations goes at 30 and not 60 (Chrome's own switch, « Use graphics acceleration », goes back).
- **Added:** programs that count the pixels they show get their count (`setVisibilityResultMode:offset:`): WebGL 2's occlusion queries and some games use it to skip what is hidden. It was ignored, and every answer was zero.
- **Fixed:** the blend factor `SourceAlphaSaturated` was refused for the alpha channel; an Apple GPU was measured, it is 1, as in OpenGL.
- **Fixed:** the guest's update job left its temporary directory behind when the machine was shut down before the job was over; the next start clears it.
- **Fixed:** the GPU may read a little past the end of a buffer without a fault (0243), and a clamp of a value that is never a number keeps its bound (`tools/gpu/mesa-patches/0031`).
- **Added:** `tools/guest-update/network-time.sh`: the time comes from `pool.ntp.org`, for Apple's server is refused with the rest of its network and the board has no battery for its clock. In the installer's first start too. The bench has no way to that server: it was tried with one of its own.
- **Changed:** the disks say that they are solid state (`DtvDiskIdentity.h`), and our USB disk driver serves reads and writes in turns (`dtv_ioturn.h`), so a program that reads does not wait behind the swap.
- **Added:** the shader tests of Pectin and Project Malum run through our translator (`tests/test_air_neighbours.py`): 135 pass, 30 are marked as not done yet. What was read of both projects, and what was taken: [the note](docs/research/2026-12-26-pectin-and-malum.md).

### An installer factory (2026-12-24)

- **Added:** `make installer` (`python -m tools.installer kit`) makes a versioned kit from the products of the builds, the same bytes twice, and refuses it whole when a file is Apple's or points at a person ([the factory](docs/installer-factory.md), [ADR 0024](docs/decisions/0024-an-installer-factory.md)). No kit is published.
- **Added:** `darwin-pi5-install`, in the kit: from the user's own restore image, on their Mac, without root, one file that is a whole disk for a Pi 5 without a bench; then `write`, on an external drive whose name has been typed ([the guide](docs/install.md)). Checked by Apple's `fsck`, not started on a Pi yet.
- **Added:** `tools/installer/apfs.py`: the owners, flags, roles and volume group of an APFS container written offline, in place of the lab's passes under QEMU.

### The night of 2026-12-24: starts, Bluetooth, the web, 8 GB

- **Changed:** everything starts sooner. By the bench's network the kernel starts 37 s after the power and not 90 (the payload is 22.6 MB and not 82), and its first picture comes 13.2 s later and not 21.5: the console has a thread of its own (kernel patch 0234), signed pages are hashed by the core's instructions (0235), the root disk is read at 299 MB/s and not 179 (0236).
- **Fixed:** each application waited 5 s at its start for a service that this board has not: an empty system configuration in the device tree ends the wait. Warm, Calculator, TextEdit and System Settings show their window after 1.6, 1.1 and 2.5 s, where it was 6.8, 6.2 and 7.6.
- **Added:** `tools/guest-update/rest-services.sh`: 41 services that can do nothing on this board are put to rest (no Apple account, no Neural Engine, no Apple server), 399 processes where there were 618; `rest-services.sh off` wakes them. A moved window goes at 57 images a second, an animation of Safari's at 58 to 60 without a stop.
- **Added:** Apple's own USB stack drives the board's controllers with `dtvusb=apple` (off by default; kernel patches 0240 and 0241, `kexts/DtvGraphics/DtvPCIBridge.cpp`, `docs/hardware/usb-apple-stack.md`), after Project Malum and Pectin: hubs, disks, audio, serial, whatever macOS has a driver for. The whole desktop ran on it, its root disk included (`m27-hw-251`); hubs and other devices are still to be plugged.
- **Fixed:** the RAM between 2 and 3 GiB was out of RP1's reach through the firmware's PCI Express window, so a USB or Ethernet buffer that landed there would have been lost: every RP1 driver now uses the window of the board's device tree (kernel patch 0239, `dtvpcie_high=0` goes back). Found with Apple's USB stack, which gives the controller any page; ours had been lucky.
- **Changed:** the boot line is cut in two (`tools.bootline render --split`, `tools.payload pack --kernel-args`, kernel patch 0238): 493 of the 1,023 bytes are in use.
- **Added:** the loader turns on the EL1 MMU and caches (identity map, VA cache maintenance, clean restore on hand-off), uses ARMv8 `crc32x`/`crc32b` and 64-byte `ldp`/`stp` copy/zero loops, prints step timings (`unpack:`, `crc:`, `copy:`), supports `PAYLOAD_CAP=` override, and unpacks `DTVPLZ41` LZ4-compressed payloads (`bootloader/src/mmu.c`, `bootloader/src/lz4.c`, `tools/payload/lz4.py`).
- **Added:** `dtvbt=1`: the Bluetooth half of the Pi 5's CYW43455 as `/dev/cu.BLTH` for macOS's own `bluetoothd` and `BlueTool`, with `tools.payload pack --bluetooth` and the blob `cyw43455-bt`; with `IOBluetoothFamily` in the prelink macOS's Bluetooth is on and finds devices (`m27-hw-237`); pairing one was not tried yet. Apple's updater `BlueTool` never reaches the chip, and no client can load code into it (`docs/research/2026-12-24-bluetooth.md`).
- **Added:** open public web access while keeping Apple's servers blocked on both paths: `webrelay.py --open` (`hil relay start --open`, 512 connections, 4 GiB/conn, 64 GiB total, 60 s/512-name DNS cache, Happy Eyeballs 250 ms, `TCP_NODELAY`) and `dtvnet_open=2` web mode in `dtv_netguard.c` (global unicast minus Apple's four verified prefixes, outgoing UDP/53 Apple DNS filter, TCP/53 and port 853 refused, QUIC allowed).
- **Added:** 8 GB and 16 GB Raspberry Pi 5 (> 4 GiB RAM) readiness: packer default raised to 16 GiB (FDT-capped, 4 GB unchanged), loader overflow guards, `< 1 GiB` arm64 mailbox allocation fix (`DtvPlatform.cpp`), PCIe 2 inbound RAM window verification (`dtv_pcie_brcm_ensure_inbound_ram`), Cadence GEM cross-bank parked-descriptor fix (`dtv_gem.c`), HVS6 40-bit and HDMI Audio DMA40 64 GiB/4 GiB-boundary fixes, 16 GB embedded-KVA compressor cap and `maxvnodes` scaling, `dtvgpu_mem=auto` + jetsam floor scaling, `DtvSysInfo` board-revision decode, host verification (`tests/test_ram8.py`), and first-boot guide (`docs/hardware/pi5-8gb.md`).

### Films at the desktop's pace (2026-12-23, night)

- **Changed:** WindowServer swaps a frame once it is submitted and prepares the next one while the GPU draws (`dtvmetal_early=1`), and the GPU draws beside the copy to the screen (`dtvfbring=2`), both in the `daily` profile: a film of 60 images a second in Safari goes from 33 to 52-55 images composed a second, and from 542 to 146 dropped of 1,800.
- **Changed:** a small draw is given only to the tiles of the screen where its vertices land (`dtvmetal_bounds=0` turns it off).
- **Added:** partial views of textures (levels, slices, a type of its own), and textures without a declared use: SpriteKit draws whole, its blur too, and the wallpaper is no longer half black in some starts under Apple's security.
- **Added:** `tools/guest-update/quiet-services.sh`: `fairplayd` and `lskdd` turned off, so that Music opens.
- **Added:** the Metal driver's lines in macOS's own log, subsystem `com.darwintv.metal`.
- **Added:** only the part of a frame that changed is copied to the screen (`dtvfbdamage=1`, in the `daily` profile, kernel patch 0230): about half of a frame while Safari plays a film. `dtvfbdamage=2` compares each partial copy with the surface: 6,358 compared, none wrong.
- **Added:** the shaders' translations are kept on disk (`dtvmetal_aircache=1`, in the `daily` profile): the window server's slow pipelines take 1.4 s at the second start, 31.3 s at the first.
- **Added:** macOS's Underscan slider for televisions that crop the picture, in the `daily` profile (`dtvfbmodes=2`, or `dtvunderscan=1` beside `dtvfbmodes=1`), after Project Malum's (MIT): the display is announced as external, with an identity. macOS does not save its value here, so a small program does (`tools/guest-update/display-keep`): it gives the value back at boot, before the login.
- **Added:** a job of the GPU is binned while the one before is rendered (`dtvgpu_overlap=1`, off by default, kernel patch 0231). Right, and no gain to see.
- **Added:** the two-plane surfaces of a screen recording can be drawn into (`dtvmetal_ycbcr=1`, in the `daily` profile), after Project Malum's (MIT), and a write-back of one plane no longer waits for the other's.
- **Changed:** a long compute job of the GPU runs in slices of about 8 ms, and the images of the desktop pass between them (`dtvgpu_slice=8`, in the `daily` profile, kernel patch 0233): beside such jobs a WebGL picture goes from 28 to 50 images a second, and the screen no longer stands still for up to 2 s.
- **Fixed:** "Restart" restarts the board and "Shut Down" turns it off (`dtvpower=3`, in the `daily` profile, kernel patch 0232); both ended in a panic after 30 s.
- **Fixed:** in the partial groups at the edge of a compute grid, a thread is told the size of its group as it is there and its index in that size, as on an Apple GPU (`tests/guest/grid_guest.m`).
- **Fixed:** a kernel with a barrier stopped the GPU for two seconds when a compute grid ended in partial groups: V3D's barrier waits for every hardware thread of the group, and those past the edge never came. Such a grid now runs in up to eight pieces of whole groups, each with the size of its own (`tests/guest/grid_guest.m`, `tests/test_air_grid.py`).

### A real Mac's security, on the board (2026-12-22, day)

- **Added:** the strict profile opens the session of macOS 27.2.1 on the Pi 5: Apple's six security modules, SIP on. `secparity` finds 56 of 59 checks as on a Mac, the three others are names of switches. Safari opens there, and WebKit runs in Apple's Sandbox.
- **Added:** WebGL in Safari under Apple's Sandbox, drawn by the GPU: 57 to 59 images a second, as in the everyday profile. The kernel lets a sandboxed program map our Metal driver when its profile allows Apple's (patch 0225, `dtvgpudriver=0` turns it off), and Mesa and `dtvdrm` do without the calls that WebKit's profile refuses.
- **Fixed:** the widgets of the desktop are drawn right (Mesa patch 0026: no thread switch inside a read of the tile buffer).
- **Fixed:** the icons macOS composes anew are right: the Metal library cuts a line or triangle strip at an index of all ones, as Metal does, and the kernel maintains the caches of a surface the GPU imports wherever it is in memory (patch 0226).
- **Fixed:** a draw that samples its own target ends the GPU job (Mesa patch 0027).
- **Added:** `dtvfbring=1`, in the `daily` profile: each image goes to one of three buffers of ours, copied by another thread, and the display takes it at its next frame (kernel patch 0227). WindowServer no longer waits for the copy: a moved window goes from 30 to 49 images a second over an inactive Finder window, from 37 to 54 over the bare desktop, and nothing is written any more where the screen reads.
- **Added:** films are decoded by the chip (`dtvhevc=1`, in the `daily` profile): the HEVC decoder of the Pi 5, for every program that plays through VideoToolbox, Safari included, in the everyday and in the strict profile. Every picture is Apple's software decoder's, bit for bit, at 368 a second for 236 in 1920x1080 and 85 for 56 in 3840x2160, and the processor is free. After Pectin's driver (MIT); `DTV_HEVC=0` in a program's environment or `dtvhevc=0` goes back to the software. `hevc-probe` checks a film from a command line.
- **Fixed:** a film that nothing covers is seen: macOS gave it to a plane of the display that our driver does not show.
- **Fixed:** the levels of the picture on HDMI (`dtvhdmirange=1`, in the `daily` profile): the firmware promised the display 16 to 235 and sent 0 to 255, so the light greys were white and the round buttons of inactive windows were gone.
- **Added:** the display's own maker, product, name and year in macOS, from its EDID (`dtvfbident=1`, in the `daily` profile).
- **Added:** FCMLA, FCADD, FMLAL and unaligned atomics for programs, as on every Mac (kernel patch 0229, `dtvisa=3`, in the `daily` profile); the emulation of LDAPUR and STLUR no longer mistakes the zero register for the stack pointer (patch 0228).
- **Fixed:** the fan's thread ran a thousand times a second and not once; the speed follows a smoothed temperature.
- **Added:** `dtvwatchdog=N`, off by default: the board's own watchdog resets it when the kernel hangs.
- **Changed:** Wi-Fi: the keys wait for the last message of the handshake, a failed join is tried again. Tested on the host only.
- **Added:** Metal copies depth and stencil planes to and from buffers, and has the blend colour (`-setBlendColorRed:green:blue:alpha:`) with its four factors.
- **Fixed:** a vector that a shader reads or writes at an address that is no multiple of its size: four accesses instead of one that wraps (`tests/test_air_alignment.py`); vectors of odd sizes in AIR (Project Malum).
- **Added:** a pipeline's reflection, read in its functions' AIR (`DtvMetalReflection.m`). SceneKit draws: it binds only what the reflection calls used, and a buffer that a function declares and does not read is no longer required.
- **Fixed:** `PerfPowerServices` no longer takes a core in the strict profile: our SMC answers under the class name that Apple's Sandbox profiles allow, `AppleSMCClient`. It uses 2 s of processor in all, where it took 85 to 92 % of a core.
- **Added:** `tools/bench/secparity`: one program that asks the same security questions of a Mac and of the guest, and compares.
- **Added:** `tools/guest-update/containers.sh` (the signer written in each application's container) and `guard-cryptex.sh` (System Integrity Protection on the files of the cryptexes).
- **Changed:** memory that is both writable and executable is refused outside `MAP_JIT`, as on a Mac, and WebKit keeps the right to run its JIT (kernel patch 0219).
- **Added:** kernel patches 0220 (the validation category), 0221 (`dtvbgwcel=`, `dtvbgwin=`: a larger share for background work, off by default: no gain measured) and 0222 (a file of the cryptexes' copy counts as in a cryptex).
- **Added:** the loader mixes the numbers of the Pi 5's hardware generator into the kernel's seed at each boot (`bootloader/src/entropy.c`), as Pectin does since 22 December; before, a counter alone made it.
- **Changed:** the `daily` profile asks for `dtvgpu_quick=3` (patch 0210): 21 to 24 % more compute dispatches a second in Toroid in two trials, nothing lost elsewhere.
- **Changed:** a USB disk transfer sleeps until its interrupt (patch 0223): the same speed, about 190 MB/s, with half the processor. `dtvusb_sleep=0` polls as before.
- **Added:** the four SHA-512 instructions for a program made for Apple's processors (patch 0224, under `dtvsha3=1`).
- **Changed:** the Metal plug-in answers a memory size that follows the machine and `dtvgpu_mem=`, takes a pipeline without a fragment function, and holds a surface from the recording of a job that reads it; the shader translator takes function tables of more than 64 entries and `frexp`.
- **Added:** what changed at Pectin and Project Malum, what we take and what we offer ([the note](docs/research/2026-12-22-pectin-and-malum.md)).
- **Changed:** on the author's SSD the everyday profile is ready about a minute sooner, with the two small volumes macOS waited for.
- **Measured:** the endurance of the night went to its end: 8 h 30, 131 rounds, 7.4 million GPU jobs, no crash; and `dtvgpu_quick=3` gives 21 % more compute dispatches a second in Toroid, nothing lost elsewhere.

### A real Mac's security, under QEMU (2026-12-22)

- **Added:** the six modules of a Mac's security start with SIP on (`dtvapplesec=255`, kernel patches 0211 to 0218): AMFI, Sandbox, Quarantine, EndpointSecurity, AppleSystemPolicy and AppleImage4. The session of macOS 27.2.1 opens under them in the virtual machine (`m27-sec-21`), and their switches have the values of a real Mac. Not run on the board, and off by default. What is measured and what is not: [facts](docs/facts.md).
- **Added:** `tools/guest-update/protect-data.sh`, `isc-volumes.sh` and `vaults.sh`: the marks, the two small volumes and the protected folders that our disk recipe leaves without what macOS expects. The missing volumes cost a minute at every boot.
- **Changed:** `tools/guest-update/pack.sh` packs no owner names: the guest asked opendirectoryd for them, which took minutes at the first login.

### A night of use: the web through a relay, a queue for the GPU, an endurance (2026-12-22, night)

- **Added:** `dtvgpu_queue=1` (kernel patches 0203 to 0205 and 0208, `DtvV3DQueue.cpp`): the GPU's jobs are queued and a thread of the kernel runs them, where a program waited for each one; an unmapped page leaves the GPU's queue before the MMU forgets it.
- **Added:** `dtvgpu_reserve=512` and `dtvgpu_mem=1536` (patches 0201 and 0202): 512 of the 8,190 GPU handles are the window server's only, and one program can no longer take all the GPU's memory.
- **Added:** `dtvmetal_fence=1` in the Metal plug-in and `libdtv-air`: the next command buffer is encoded while the GPU draws the last one; a second thread waits for the GPU and writes the surfaces back.
- **Added:** `dtvmetal_auto=31`: Metal's answers follow the image that asks. No boot profile names a program any more ([the note](docs/research/2026-12-22-metal-answers-by-caller.md)).
- **Added:** the boot profiles `daily` and `minimal` (`configs/macos-27/profiles`, `tools.bootline`), one argument a line with its reason and its off switch.
- **Added:** a relay that refuses by default (`hil relay`, `hil_tools/relay`) and `webproxy.sh`, macOS's proxy to it: ten real sites are shown in Safari, Apple's names are refused, three bad certificates are refused ([what protects it](docs/web-access.md)).
- **Added:** an endurance run that stops and halts by itself, and its judge (`tools/bench/soak`).
- **Added:** `dtvmetal_wrapper=1`: `MTLCopyDeviceForRegistryID` answers our device outside WindowServer, which the login window needs.
- **Changed:** HDMI is the audio output when the screen says it has sound, the null device otherwise.
- **Changed:** the bench's command loop lives through the death of WindowServer, with a second transport (`gtftp.pl`).
- **Added:** `dtvmetal_gpuout=1`, with `dtvgpu_import=1`: a GPU job writes each picture back to its surface, in place of the processor; and `dtvfbpace=1`: a frame's period runs from the end of the frame before. On a fresh desktop a moved window goes from 44–48 to 49–55 images a second; with several glass windows open it stays at 26 to 30.
- **Added:** `dtvgpu_quick=N` (patch 0210), off by default and not run on the board: 1 looks at the end of the GPU's cache clean every microsecond, 2 wakes only the threads whose wait has ended. For programs with thousands of short compute jobs a frame.
- **Added:** `dtvmetal_dtrace_only=NAME,NAME` (the trace of the draws for the programs named) and `float-probe` (what the GPU answers for NaN, infinities and tiny numbers), to find the noise in some icons; neither run on the board.
- **Fixed:** about one boot in 256 had a black screen: the loader took a byte of the firmware's log for the end of a line and found no framebuffer.
- **Fixed:** the last change of a window could stay unseen until the next one: WindowServer shows its frame right after `-commitAndWaitUntilSubmitted`, which we did not order with the drawing.
- **Fixed:** a USB disk command that gets no answer is recovered and tried again, four times in all (patch 0209). Its recovery reset a running endpoint, which the controller refuses, and left the old transfer on the ring.

### WebGL in Safari, the monitor's EDID, FJCVTZS in the vector, Core Image and OpenGL, and sound on HDMI (2026-12-21, afternoon and evening)

- **Added:** `dtvmetal_mac2=name,name` in the Metal plug-in (`tools/gpu/metal/DtvMetalDevice.m`): `-supportsFamily:` answers yes to MTLGPUFamilyMac2 (2002) for the programs named, which ANGLE needs to take its Metal backend on macOS, and a draw into a view of a texture is written back through the texture it views (the canvas stayed white while `readPixels` was right). On the board (`m27-hw-90`, WebKit's GPU process in `dtvmetal_procs` and `dtvmetal_mac2`): a known scene in WebGL 1 and 2, 9 of 9 pixels read back right and drawn on screen, a rotating triangle for 60 s at 58.5 images a second with no context lost, the bench page's WebGL 57.3 to 58.0 images a second (`2a7f2b6`).
- **Added:** `DtvEdid` (`dtvedid=1`, core `dtv_edid.c`, shell `DtvEdid.cpp`, EDID parsing after Project Malum's `display_edid.cpp`) and kernel patch 0199 (a firmware property call with the request's own size, `dtv_platform_fw_property_req`): the firmware refuses GET_EDID_BLOCK (0x00030020, status 0x80000001), the per-display tag GET_EDID_BLOCK_DISPLAY (0x00030023) answers on display 7 (HDMI1), and the extension block is read from the display block 0 came from. On the board (`m27-hw-91`): the PiKVM's capture dongle, "HDMI TO USB", maker HJW, product 0x2130, EDID 1.3, one extension, preferred 1920x1080 at 60 Hz (148.5 MHz), then 1280x720 at 60 and the established and standard modes; the extension says the sink is HDMI and takes basic audio, and the firmware's one display is 1920x1080x32, pitch 7680 (`ae5bf87`).
- **Added:** kernel patch 0200 (`dtvjscvt_fast=1`): FJCVTZS computed in the EL0 synchronous vector itself, before any register is saved, after Project Malum `f4919d3` (design only); the conversion (`dtv_jscvt_fast.h`) is checked against Apple hardware over 10.2 million cases (`tests/test_jscvt.py`). On the board (`m27-hw-92`): 2,000,058 of 2,000,058 right, 117 ns each instead of about 230; Safari's integer test 6,806 → 3,357 ms; the desktop unchanged (moved window 45.3 to 50.5 images a second) (`ae5bf87`).
- **Added:** `dtvmetal_ci=name,name` in the Metal plug-in: the arguments and return type of a `[[stitchable]]` function are built from the function's AIR (`stitchable.m`, checked against an M4's own answers), Metal answering them only through the device's compiler, which is nil here and made Core Image write through a null pointer. On the board (`m27-hw-94`): Core Image stitches its program and runs it on the V3D, the probe's pixel 8 34 81 255 as on an M4; Preview shows a PNG and a HEIC (`15894dc`).
- **Added:** OpenGL on the GPU behind `dtvgl=1`: Apple's renderer gives GLCoreIR records, converted on the board with Apple's own converter (`libGLDPlugin32023` and GPUCompiler's `libLLVM`, `glcoreir.m`) to AIR; a CGL context draws its triangle (centre 0 255 0, corner as cleared). A program that touches OpenGL must be named in `dtvmetal_apple5=` (Chess aborted, reopened at login, `m27-hw-94`) (`15894dc`).
- **Added:** `DtvHdmiAudio` (`dtvhdmiaudio=1|2`, core `dtv_hdmiaudio.c`, shell `DtvHdmiAudio.cpp`, after Pectin `drivers/audio/`): finds the picture on HDMI1, programs MAI, InfoFrame, N/CTS and DMA40 channel 10 on DREQ 17; the DMA waits on a DREQ that never comes (`m27-hw-93`, `-94`). Register dumps and experiments are logged when the DMA does not move (`15894dc`). Fed by the processor, the MAI gave the first sound: a 1 kHz tone for 30 s, 47,999 frames a second, recorded by the PiKVM's capture dongle at -23.0 dBFS RMS (`m27-hw-96`, `d60b729`).
- **Added:** Core Audio on HDMI, `dtvhdmiaudio=3` and the plug-in `tools/audio/hdmi` ("Raspberry Pi HDMI", 48 kHz stereo): the plug-in writes the mix into a ring shared by a user client, and a time-constraint thread feeds the MAI's FIFO from it every 150 us. A tone played by `afplay` is recorded whole, alone and with Chess open, no wake finding the FIFO empty (`m27-hw-101`). Off by default (`843c713`).
- **Added:** `dtvmetal_varcache=1`: CoreAnimation's finished variants kept in the disk cache. At Safari's second launch 37 to 52 hits for 57 to 65 misses an interval, 31 ms a variant instead of about 53, the CSS animation unchanged (`m27-hw-98`). Off by default (`815c411`).
- **Fixed:** HDMI audio through the DMA: its request line is 13 on the bench's D0 stepping, not the C1's 17 (`dtv_hdmiaudio_dmas`, by the HVS's revision). `dtvhdmiaudio=3` now feeds the DMA's ring every 4 ms instead of the FIFO every 150 us (`dtvhdmiaudio_feed=1` keeps the old way): no frame lost through Core Audio, about 5 ms of processor a second (`m27-hw-103`, `-109`).
- **Added:** the volume and the mute act on HDMI (`tools/audio/hdmi`), a moved volume without a click; recorded from -23.0 dBFS at 100 % to -59.2 at 25 % (`m27-hw-109`).
- **Added:** `dtvfbmodes=1`: 1600x900, 1440x900, 1280x800, 1280x720 and 1024x768 beside 1920x1080, scaled by the HVS on an unchanged HDMI signal, after Pectin's plane words (`dtv_modes.c`, `dtv_hvs_scale`). All shown on the board (`m27-hw-109`, `-110`, `-112`).
- **Added:** CoreAnimation's variants made by partial evaluation of the shader instead of a whole optimisation each (`tools/gpu/air/air_specialize.c`; `dtvmetal_varslow=1` is the old way). A variant costs 1 to 16 ms on the Pi instead of about 50; the browser benchmark's CSS animation runs at 42 to 44 images a second in a new Safari, where it ran at 0.9 to 1.7 (`m27-hw-113`).
- **Added:** OpenGL in a window (`tools/gpu/metal/gldrawable.m`, `dtvgl=1`): Apple's renderer draws in our IOSurfaces and AppKit's image queue shows them. Grapher draws its 3D and 2D documents (`m27-hw-112`). For it, the pipeline's arguments are listed to the renderer, a buffer says the storage mode it was asked for, inline bytes share blocks, and one program can no longer take every GPU handle (it took the window server down, `m27-hw-109` to `-111`).
- **Measured:** three hours of applications and Safari with WebGL on: 60 rounds, the WebGL 2 scene right in 60 of 60, WindowServer the same process, no new crash report, no panic, no GPU fault (`m27-hw-97`).
- **Added:** research notes: GLCoreIR and Apple's converter, Core Image on our device, HDMI audio (`docs/research/2026-12-21-glcoreir.md`, `2026-12-21-core-image-metal.md`, `2026-12-21-hdmi-audio.md`).

### Metal features, OpenGL's renderer, and a Chess frame timed (2026-12-21, night)

- **Added:** `MTLHeap` in the Metal plug-in (`tools/gpu/metal/heap_account.h`, `tests/test_heap_account.py`): an automatic heap accounts ordinary allocations against its size, refuses what does not fit, gives the space back on release; placement heaps refused by name. `heap_probe` passes 24 of 24 checks on the board (`m27-hw-82`).
- **Added:** texture views with a swizzle (`rwa_texture_view_swizzled`, `tests/test_air_swizzle.py`): composed on top of the format's own swizzle when sampled or read; `-swizzleKey` in Apple's encoding. 8 of 8 right on the V3D (`m27-hw-82`).
- **Added:** `dtvmetal_msaa=name,name`: `-supportsSampleCount:` answers yes for 4 to the programs named; the resolve is made at `endEncoding` (`tests/test_air_msaa.py`, `msaa_probe`: 10 of 10 on the board, `m27-hw-85`).
- **Added:** `dtvgl=1` (the accelerator names `AppleMetalOpenGLRenderer`) and `dtvmetal_apple5=name,name` (Apple1 to Apple5 for the programs named). A CGL context on the V3D clears and draws nothing: the renderer's functions come from `newFunctionWithGLCoreIR:`. Both off by default (`m27-hw-81`, `m27-hw-82`).
- **Added:** kernel patch 0198, `dtvgpu_jobtime=NAME` (`dtvgpu_jobtime_n=N`): one line per GPU job of the program named, bin and render times, list sizes, BOs, binner overflow. Chess's main pass renders in 12.0 ms (`m27-hw-86`).
- **Changed:** the bitcode reader names the first bytes of what is not a module; the plug-in prints the first 64 bytes of a refused function's `bitcodeData`, once.
- **Changed:** the shader translator's loop cap (`air_cap_loops`) spares the loops whose trip count Mesa's analysis proves, so constant loops unroll (`tests/test_air_loop_cap.py`); Chess's GPU time an image 32 → 28 ms (`m27-hw-87`).

### The cores' clock, a 47-bit address space and the web (2026-12-20, night)

- **Added:** `DtvClock` (`dtvclock=1|2|3`, cores `dtv_clock.c` and `dtv_clockgov.c`, the governor after Pectin's `cpu_dvfs_governor.hpp`, MIT): reads the ARM, V3D and CORE clocks (`m27-hw-65`: ARM ran at the firmware's minimum, 1,500 MHz), raises ARM to 2,400 MHz with an 80 °C thermal guard (`dtvclock=2`, `m27-hw-66`: moved window 44.8 to 47.8 images a second, Chess 213 images in 40 s at 44 ms an image, at most 68.0 °C under 90 s of load on four cores, throttled word 0), or scales ARM across 10 levels from 1,500 to 2,400 MHz by CPU load (`dtvclock=3`, `m27-hw-69`: moved window 45.0 to 48.8, Chess 214 images). The firmware reports the V3D at 500 MHz; timed against the system timer, the GPU executes at its maximum, 1,150 MHz, while it works.
- **Added:** `DtvSysInfo` (`dtvsysinfo=1`, core `dtv_sysinfo.c`, after Project Malum's `sysinfo_pi5.cpp`, MIT): publishes `effective-production-status-ap`, the memory's maker (`dram-vendor` and `dram-vendor-id`: Micron, JEDEC `0xff`, via `readmr 5`), the firmware's version (`system-firmware-version` via `bootloader_version`), and `cluster-type` / `p-core-count` on the live `IODeviceTree` registry (`m27-hw-65`).
- **Fixed:** `IOPrimaryInterface` on `en0` (`DtvEthernet` and `DtvNullEthernet`): set again when the interface is opened, after `IONetworkingFamily` rewrites it while naming the unit; reads Yes on the board (`m27-hw-66`).
- **Added:** kernel patch 0195: 47-bit address space on the macOS variant (T0SZ and T1SZ 17, full L1 table, `MACH_VM_MAX_ADDRESS_RAW` `0x7ffffe000000`). On the board (`m27-hw-67`), a process's map ends at `0x7ffffe000000` (131,067 GiB), 1,024 GiB can be reserved in one range (32 GiB before), and WebKit's content process gets past `Gigacage::ensureGigacage()`.
- **Added:** kernel patch 0196: EL0 emulation of `FRINT32Z`, `FRINT32X`, `FRINT64Z` and `FRINT64X` (`FEAT_FRINTTS`, `osfmk/arm64/dtv_frintts.h`, counted as `frintts` under `dtvtrap=1`). On the board (`m27-hw-68`), 376,079 instructions are emulated with no SIGILL, WebKit's content process lives, and canvas 2D draws at 60.1 images a second; one emulated instruction costs 240 ns for FRINT32Z and 229 ns for FJCVTZS (`m27-hw-69`).
- **Added:** kernel patch 0197 (`dtvpacjit=1`): a PAC word that traps in JIT memory is rewritten in place, once, with the pager's one-for-one table. On the board (`m27-hw-73`) the bench page's floats 2,689 → 259 ms, its sort 3,749 → 234 ms, JSON 90 → 55, DOM 128 → 116; the integer test unchanged (FJCVTZS); the desktop as before.
- **Added:** `DtvNullAudio` (`tools/audio/null`, after Project Malum's `malum-audio/null/`, MIT): CoreAudio HAL plug-in publishing "Raspberry Pi Null Audio" (2 channels, 48,000 Hz, Virtual) so applications have an output device (`m27-hw-67`: `afplay` of a 1.49 s sound returns in 3.15 s).
- **Added:** `tools/cryptex` (`app-cryptex.sh`, `install-app-cryptex.sh`): extracts `Cryptex1,AppOS` from the restore image on the host and lays it out under `/System/Volumes/Preboot/Cryptexes/App` on the board without touching the system volume (3,254 entries, Safari's signature valid, Safari opens in 19.5 s; `m27-hw-67`, `m27-hw-68`).
- **Fixed:** the shader translator's four small faults (`tools/gpu/air`, guarded by `tests/test_air_malum.py`): `[[front_facing]]` read as an 8-bit integer is widened via `b2i8` instead of `u2u8`; a local pointer array mixing device and threadgroup memory is refused with a sentence; draws clear only bound colour targets instead of all eight; 64-bit `mad_sat` is implemented (`m27-hw-68`: 256 of 256 exact each for unsigned and signed on the V3D).
- **Fixed:** the NVMe host test's fake (`tests/nvme_host.c`): `sleep_us` now reads the core's queue and wake counters under the core's lock, fixing the false "lost wake-up" failure seen on GitHub's Mac runner (`test_wakeup_window` guards it).
- **Added:** `DtvHvs` (`dtvhvs=1|2`, core `dtv_hvs.c`, after Pectin's `drivers/display/`, MIT): reads BCM2712's HVS6 channels and the plane each runs (`m27-hw-71`: layout D0, version `0x2454`, channel 1 scanning the console frame, 1920x1080 at `0x3f400000`, pitch 7680, at 60 Hz). `dtvhvs=2` flips once to a buffer of ours and back, with a list built as Pectin builds its own from the firmware's plane at 0x600 (`m27-hw-75`: our list taken, then the firmware's again). The frames are still copied by the TFU.

### The shader translator's arithmetic, and the machine's name (2026-12-20)

- Fixed: shaders with 64-bit integers or constant tables indexed at run time no longer abort on V3D; negative `short` and `char` values, `half`
  stores, saturating operations, threadgroup buffers and buffers without an address space are translated right. 156 kernels and 46 draws are
  compared with known results, on softpipe in the tests and on the board.
- Fixed in Mesa (patches 0020, 0021): v3d's integer vertex formats, and a conditional 32-bit multiply that spoiled the next one.
- Added: `product-name`, `product-description` and `product-soc-name` in the device tree; the loader writes the board's revision in them.

### The Pi 5's own devices (2026-12-19, in progress)

After Project Malum's drivers (MIT). Every one is off unless its boot argument is given.

- **Added:** kernel patch 0178 and `kexts/DtvGraphics/DtvPlatform.h`: what the kernel gives our kext of the board, RP1 and
  its interrupts, the firmware's property calls, the blobs of a payload.
- **Added:** kernel patch 0179, `dtvrtc=1`: the PMIC's real-time clock. Read on the board; this one has no battery, so the
  calendar still starts at the payload's time there.
- **Added:** `dtvfan=1|quiet|max|off`: the fan, by Raspberry Pi OS's curve. On the board the die goes from 72 to 62 °C in
  38 s; nothing turned the fan before.
- **Added:** `dtvbutton=1`: the power button, as a HID power key. Its press and its release reach macOS on the board.
- **Added:** `dtvwifi=1`: the Pi 5's Wi-Fi. The driver scans and joins a WPA2 network when `dtv-wifi`
  (`scripts/build-wifi-tool.sh`) asks for it, and never by itself. On the board, with its firmware, it hears six networks in
  both bands (`m27-hw-15`); joining one was tried over a fake access point only. The firmware is not ours to give:
  `tools.payload pack --blob NAME=FILE` carries the file you have; without it the driver stops once the chip is identified.
- **Added:** kernel patch 0187: programs that run JavaScript no longer die on an instruction that the Pi 5 does not have.
- **Added:** kernel patch 0181 and `dtvfbgpu=1`: the GPU copies each frame to the screen, where the processor took 10 ms of
  the 16.7 a frame has. Not run on the Pi 5 yet.
- **Added:** `tools/guest-update` and `dtvupdate=1`: the boot payload can carry an update of our files on the disk, so that
  the SSD need not go back to the Mac for each.
- **Added:** `dtveth=1`: the Pi 5's Ethernet, as `en0` in the place of the null controller. It stays on the local network
  (`dtvnet_open=1` opens it). On the board macOS takes an address by DHCP and 220 pings of 220 come back (`m27-hw-11`).
- **Added:** kernel patch 0182 and `dtvnvme=1`: an NVMe disk, on QEMU's PCIe and on the Pi 5's external connector, whose
  writes reach the medium when the system asks for it. Under QEMU, macOS writes and reads it back exactly (`m27-nvme-01`).
  On the board, whose connector is empty, the driver says so in a quarter of a second and stops (`m27-hw-12`; patch 0186).
  `tools.qemuboot --nvme-disk FILE` attaches one.
- **Added:** a network guard for the drivers to come: the guest stays on the local network unless told otherwise.
- **Added:** the WPA2 side of the Wi-Fi driver, tested against an access point of its own and not wired yet. A key is never
  set twice, whoever plays old messages back, and an access point whose signed capabilities are not its beacon's is refused.
- **Fixed:** kernel patch 0180: two drivers that looked the device tree up at the same time could panic the kernel.
- **Fixed:** with `dtvmetal_async`, the plug-in read pages that CoreAnimation had already given back (WindowServer, signal
  11, one boot in five): they are now read during the commit. `isComplete` no longer says yes while work is left to run.

### A processor at rest (2026-12-20, `m27-hw-50` to `m27-hw-58`)

Services of macOS that ran for nothing took more than half of the processor, for ever. Three minutes after a start it is now 95 %
idle, where it was 43 % after ten, and nothing crashes any more. The moved window keeps 37 to 41 images a second without a dip.

- **Fixed:** every app extension died at its first message and was started again: the five voices of the speech synthesis, 50 times
  each in ten minutes, a widget, the importers of Spotlight (kernel patch 0194).
- **Fixed:** `diskarbitrationd` knew no disk, so macOS mounted none by itself and `filecoordinationd` crashed in a loop. Our kext took the
  name of an icon off the disks, an old try for the desktop's icon (Q180), and that daemon refuses a disk without one.
  `DtvMediaIcon` is gone (Q187).
- **Fixed:** `diskutil` answers. It waited for ever for `fskitd`, which stopped at each start: it needs Apple's `lifs.kext`, the kernel's side of the file
  systems that are extensions. That kext is linked in now, and `tools/prelink` can place a segment of ours in a hole between two of Apple's, for want of room
  after them.
- **Added:** `AppleSMC` (`dtvsmc=1`): the temperature of the chip and the speed of the fan, where macOS looks for a Mac's sensors.
  `PerfPowerServices` counted to four billion for want of an answer, one core busy; it has used 1.6 s since. After Project Malum's
  driver, with its end-of-list code corrected.
- **Changed:** `mobileactivationd` is not started (`dtvhidepath=`). It needs a Secure Enclave, the Pi has none, and it stopped itself at every
  start. Nothing tells macOS that the machine is activated.

### The first application on the GPU, and the disk's icon (2026-12-20, `m27-hw-38` to `m27-hw-49`)

Apple's Chess opens on the Pi 5 and is drawn by its GPU: wood, reflections, shadows. On the way, faults that had nothing to do
with it:

- **Fixed:** "Macintosh HD" has its picture on the desktop (Q180). `tools/guest-update/volume-icon.sh` uses the place macOS
  keeps for a picture of the user's, on the Data volume, with the system's own picture.
- **Fixed:** no program had OpenGL, not even the software one (kernel patch 0191).
- **Fixed:** macOS's scheduler of background work hung at every start, and whoever asked it for a task with it (kernel patch
  0192).
- **Fixed:** Apple's push service crashed every ten seconds, and whoever waited for it waited for ever. It wants the type of
  the machine, which our device tree did not give (`/product`, `sub-product-type`).
- **Fixed:** a program whose Metal window has an odd width died while its image was copied (kernel patch 0193).
- **Fixed:** an instanced draw read the matrices of its objects anywhere in memory (Mesa patch 0019).
- **Fixed:** every wait of macOS's Swift programs lasted 0.000 s, and whoever waited in a loop burned a core: `imagent` two and
  a half of them, `axassetsd` one, a load of 286. That code counts in ticks of 24 MHz, the rate of every Mac, and the Pi 5
  counts at 54. The loader now sets the counter to 24 MHz and measures it (`bootloader/src/counter.c`, `dtvcounter=0` leaves it
  alone). Found by Project Malum, which does it in its firmware.
- **Fixed:** macOS's own wallpaper is a film, which those waits had kept from starting. Its pictures come in two planes, and
  the GPU plug-in took the first alone: a red desktop. It takes both.
- **Added:** kernels can write `BGRA8Unorm` and the two `_sRGB` formats on the V3D; pipelines without a fragment function
  (shadow maps); depth textures that also ask for shader writes.
- **Added:** `dtvmetal_apple2=NAME`: says yes to the programs named when they ask for an Apple2 GPU. Chess wants one.

### Room for applications on the GPU (2026-12-20, `m27-hw-37`)

- **Changed:** kernel patch 0190: the GPU driver takes 8,192 buffers at once, where 1,024 were shared by every program and the
  desktop alone held 824. A refusal is now logged with the program that asked, and so is the count from 1,024 up, at each
  doubling. 1.1 MB of memory.

### Shaders kept for the next boot (2026-12-19, `m27-hw-29` to `m27-hw-36`)

- **Added:** `dtvmetal_cache=1`: the GPU programs compiled once are kept on the disk (Mesa patch 0018). Five icons drawn from
  nothing take 24 s instead of 42. WindowServer gains little: most of its time goes into translating Apple's programs,
  before the part that is kept. Off by default.
- **Fixed:** WindowServer kept none: Mesa refuses a cache to a program whose real user is not its effective one.

### A window that moves (2026-12-19, `m27-hw-21` to `m27-hw-28`)

A window of 640×480 moved over the desktop: less than one image a second, then 20, then 30 to 32.

- **Faster** (20 to 32): the window server's main thread no longer waits for the GPU to release what it has finished with
  (36% of its time), and the check of the programs' pages uses the processor's CRC-32C on four lanes
  (`tools/gpu/metal/pages.h`).
- **Added:** `dtvgpu_import=2`: the GPU draws into WindowServer's own surfaces, with no copy. Right, but slower today (15
  images a second against 20): what is sampled after it was drawn is converted whole, each time.
- **Faster** (less than one to 20): the plug-in
  read the whole of a window's texture again at each of the 30 draws of an image, to see whether it had changed, in
  memory that the processor reads uncached: 1.25 s of the 1.3 s an image took. A buffer now counts its changes
  (`tools/gpu/metal/follow.h`) and is read again only after one.

### Icons drawn by the GPU (2026-12-19, `m27-hw-16` to `m27-hw-20`)

The icons of folders and disks were empty: macOS draws them in a process that had no Metal. The disk's own icon on the
desktop is still missing (Q180).

- **Changed:** the boot sets of the Pi 5 name two programs in `dtvmetal_procs=`: WindowServer and `iconservicesagent`.
- **Added:** `libdtv-air` gives `MTLPixelFormatStencil8` on a GPU that has no stencil alone.
- **Fixed:** Mesa patch 0017: a compute shader may have thread groups of 256 on the V3D, where 32 or 64 was the most.
- **Fixed:** what a compute shader writes into a texture over an IOSurface is written back to the surface.
- **Changed:** the media of our disks name no icon of their own, so that macOS gives their volumes the standard one: the
  icon that Apple's storage family names is found by a service that only knows Apple's kernel. Seen on the Data volume.

### One GPU job for the draws of one target (2026-12-19)

On the Pi 5, windows dragged with the mouse: 7 images a second at the median and 18 at most (gpu20, `m27-desk-16`), where
gpu19 showed 2 and 4 while Spotlight and System Settings were used, counted on its HDMI output.

- **Faster:** Mesa patch 0015: `libdtv-air` sets the framebuffer for each draw, and v3d then submitted each draw as a job
  of its own, with a load and a store of the whole target in each: some 250 jobs an image. The draws of one target now
  share a job, and a buffer that is only read no longer ends one. On the Mac, 200 draws are 1 job instead of 200
  (`v3d-dryrun --draws`).
- **Changed:** Mesa patch 0016: a job names at most 768 BOs and those of one more draw (DtvV3D takes 1024). Kernel patch
  0176: 8 MiB of binner overflow memory instead of 1, on the macOS route.
- **Added:** `dtvmetal_stats=N`: what a frame costs, one line every N seconds (`tools/gpu/metal/README.md`).
- **Added:** kernel patch 0177: every HID interface of a composite USB device is bound, so the mouse of a wireless
  receiver is, and not only its keyboard. Seen on the board (`m27-desk-16`).
- **Faster:** a frame holds its swap 1/60 s, the copy to the screen included, where it was 27 ms.

### The black wallpaper and the ten-minute wait on the V3D (2026-12-19, `m27-desk-11` and `m27-desk-12`)

- **Fixed:** `[[vertex_id]]` and `[[instance_id]]` reach the vertex stages of the Pi 5's V3D. `libdtv-air` names the
  system values a stage reads, and gives a stage without attributes a vertex state of no elements. CoreAnimation's
  generic pipeline drew from a vertex number that nothing had loaded: lost layers, and the MMU violations of every V3D
  boot. After Project Malum's `f2e64b4` and `ffacb84` (MIT).
- **Faster:** Mesa patches 0013 and 0014, from Project Malum and Pectin (MIT): that pipeline's fragment shader compiles in
  2.3 s instead of 38 s on the Mac. On the Pi 5 it took about 200 s, twice a boot.
- **Faster:** the plug-in writes a surface back once a command buffer, where it did once a draw.
- Seen on the Pi 5 (gpu18, three boots): no MMU violation, the wallpaper each time, that shader in 15 to 19 s instead of
  200, and the desktop 4 to 5 minutes after power-on instead of 11 (`HIL_JOURNAL.md`, 2026-12-19 15:55Z).

### CoreAnimation's shaders that blend by themselves, and the start of the cores (2026-12-19)

The shaders are not seen on the board yet; the cores are (`m27-desk-14`).

- **Fixed:** the plug-in gives CoreAnimation's fragment shaders `fc_framebuffer_fetch` true. Those that blend by
  themselves, the generic one among them, or whose image is what they draw over, returned NaN: black boxes for the text
  and title bars drawn while their own pipeline was being made, and the black band under the menu bar.
  `dtvmetal_fetch=0` turns it off.
- **Faster:** the generic shader is compiled for each draw's configuration instead of whole: a few hundred instructions
  instead of 45,000, and no 15 to 19 s wait. `dtvmetal_inline=0` turns it off.
- **Fixed:** in `libdtv-air`, a half that goes through a vector, a copy or a select stays a half. It was taken for an
  integer, and the generic vertex stage's colour was 0. Checked against Apple's GPU on the Mac, configuration by
  configuration.
- **Fixed:** kernel patch 0175: the boot CPU may signal a core before its own registration (a panic at the start of the
  cores, 2 boots of 8 on the Pi 5). Ten boots of ten with it.
- **Added:** `scripts/build-mesa.sh --host-v3d` and `v3d-dryrun` (`tools/gpu/dryrun`): the Pi 5's shaders and command
  lists on the Mac, with no GPU.

### WindowServer's compute, right on the V3D (2026-12-18, `m27-desk-9` and `m27-desk-10`)

- **Fixed:** on a Gallium driver that cannot store to an image without a format (Mesa's `v3d`), `libdtv-air` gives a
  compute state's image loads and stores the format of the image bound at the dispatch. WindowServer's
  `sum_rgba_columns` and `sum_rgba_rows` wrote only the red of their RGBA32Float image; they now write all four channels
  on the Pi 5. `RWA_FORMAT_IMAGES=0|1` forces it off or on. Render pipelines that store to an image are not covered.
- **Added:** the compute trace, off by default: `dtvmetal_ctrace=N`, `dtvmetal_ctrace_dump=1` and
  `dtvmetal_print_cs=SUBSTR` (`tools/gpu/metal/README.md`).
- The desktop on HDMI is not settled by the fix: the same SSD and set draw the wallpaper in some boots and black in
  others, and the window's text likewise; one boot had both (`HIL_JOURNAL.md`, 2026-12-19 10:58Z). See the entry
  above for the cause.

### The desktop on the Pi 5 (2026-12-18, `m27-desk-3` and `m27-desk-4`; Q186 answered)

The first macOS 27.2.1 desktop on the real board, from the USB SSD, on one core and then on four. The recipe, the
commands, the 1-core/4-core table and the criteria are in `configs/macos-27/lab/README.md`, « The desktop on the
Pi 5 »; the runs in `HIL_JOURNAL.md` (entries of 2026-12-18 09:47Z and 10:28Z); the board facts in `docs/facts.md`.

- **The SSD written by the author** (09:30Z): `dd` of `apfs/ssd-27.2.1-gpu7c.img`, a clone of the `gpu7c` base
  (69 258 444 800 bytes, 390 MB/s), on the HIKVISION PSSD (128 GB).
- **`m27-desk-3`, one core** (prelink `g1-hq4`, kernel `w28`, ADT `--pcie-brcm`, the boot line of QEMU's
  `m27-mu-58`, `cpus=1`; `logs/uart_20261218-054710.log`): `Got boot device = …DtvUSBBlock…HIKVISION
  PSSD…Container@2/…/Macintosh HD@1`, the APFS System volume as the root, `/sbin/launchd` at +85 s; the first
  WindowServer takes its early exit after 27 s; the Dock 8 min 55.6 s after the first WindowServer's spawn,
  WallpaperAgent 7 s after the Dock, the Keyboard Setup Assistant 1 min 21 s after it; 0 panic. **On HDMI, the same
  frame on six byte-identical captures over 19 min** (`logs/screen_desk3_t20.jpg` to `t40`): a desktop with a still
  Apple wallpaper drawn by macOS (a Golden Gate photograph, likely the Aerials still), the Finder's menu bar with
  Spotlight (no clock, no Control Center), the Dock with five icons (the Finder's whole, unlike QEMU's), the
  « Macintosh HD » label without its icon, the cursor, and the Keyboard Setup Assistant macOS opened for the USB
  keyboard. Criteria on the board: (a) yes, (b) partly, (c) five icons (the Dock's background not assessed), (d) the
  label only, (e) not injectable from the bench (macOS reacted to the physical USB keyboard).
- **`m27-desk-4`, four cores** (the same set with `cpus=4 ml-timeout-lock-scale=100
  ml-timeout-ticket-lock-scale=100`; the SSD's second boot, the first login's work already done;
  `logs/uart_20261218-062802.log`): `DtvCPU: 4 of 4 CPUs running` at +88 s, 0 panic; the first WindowServer keeps the
  session and draws (no early exit); the Dock 5 min 00.7 s after its spawn (one core: 8 min 55.6 s); the same desktop
  on HDMI from the capture 12 min 17 s after the run's start (one core: 16 min 28 s) to the end, 23 min.
- **`docs/facts.md`:** three rows in « The macOS 27.2.1 set on the bench unit » — the macOS root mounted from the USB
  SSD through `DtvUSBBlock`, four cores started on the board under the macOS 27 kernel, and the serial console's lag
  with `launchd_log_serial=1` (none at launchd's first lines, ≈ 16 min at the Dock's spawn line in `m27-desk-3`, ≈ 36
  s in `m27-desk-4`; the HIL journal's "about ten minutes" is the same effect): times are read from launchd's stamps.
- **`docs/open-questions.md`:** Q186 answered; Q183 gains the Pi 5 four-core run (the report `reports/smp-q183` had
  already answered it in part: the kernel's SMP is sound, the cost is the plug-in's synchronous `-commit`, and the
  opt-in `dtvmetal_async=1|2`); its QEMU four-vCPU boot with `dtvmetal_async=2`: 0 panic and a desktop forming at T+55, but slower than one vCPU (Dock 35 min 54 s after the first WindowServer vs about 24 min) and command buffers up to 554 s behind their commit: no gain under TCG, the mode stays opt-in. Q179
  and Q180 note the board's wallpaper and its whole Finder tile.
- **Bench-side only:** `work/mission-apfs/pi5/mk-pi5-set.sh` takes `CPUS=` and `HIDEPATH=`; the sets
  `build/netboot/m27-desk-3` and `m27-desk-4`.

### The usable desktop mission (night of 2026-12-18, `m27-mu-51` to `m27-mu-59`, partial — not reproduced in `m27-mu-59`)

One night (01:36Z to 09:36Z) to turn the `m27-mu-49` frame into a desktop one can use under QEMU — (a) wallpaper,
(b) clock and Control Center, (c) the Dock's background and ≥ 3 icons, (d) the disk icon and its label, (e) an
injected keyboard and mouse that change the frame, held 10 min and reproduced on a new clone — then on the Pi 5. The
mission state and the worker reports are in the bench tree (`~/dev/darwintv-apple/macos27/work/mission-apfs/`:
`ETAT.md`, section « Mission bureau utilisable (nuit) », `reports/night-*`); the recipe, the per-boot table, the input
injection and the bench sequence are in `configs/macos-27/lab/README.md`. **Outcome at writing: partial** — (c) the
Dock's five tiles are drawn (`m27-mu-52`, `m27-mu-53`, `m27-mu-58`; held 15 min in `m27-mu-53`), its background is
not; (e) the mouse works on the captures of the best boot `m27-mu-58` (macOS's cursor follows the injected move, a
hover over the Finder in the Dock shows its label), the keyboard's reports reach IOHIDFamily with no visible effect;
(a), (b) and (d) not reached. The reproduction of `m27-mu-58` on a new clone (`m27-mu-59`): **not reproduced** (WindowServer fell back to the software cursor, `failed set_cursor_surface`; 23 040 full-frame swaps, black desktop at T+45; Q184). On the Pi 5
the macOS 27 kernel boots and its USB stack finds a keyboard and the SSD; the SSD does not hold the root yet —
writing it is the author's step (done that morning: the entry above).

- **`tools.qemuboot --input` / `--qmp` and `tools.qemuinput`** (commit `a17d48a`): `--input` attaches QEMU's
  `usb-kbd` (port 2) and `usb-tablet` (port 3) on one `qemu-xhci`, sets `highmem=on` and the payload's PCIe ECAM, and
  opens a QMP socket (`<work>/<NAME>.qmp.sock`, the `# qmp:` line of `NAME.meta.txt`); `python -m tools.qemuinput
  --sock S click X Y | move X Y | key COMBO | type TEXT` drives them (an absolute pointer scaled from the framebuffer
  to 0..32767). The default argv is unchanged. Tests: `tests/test_qemuinput.py`, `tests/test_qemuboot.py`.
- **Patch 0171, USB HID over the xHCI core** (`ed0ed4d`, kernel `w27`, macOS kext ABI only): the core binds a HID
  interface on its interrupt IN endpoint (its own ring, the report descriptor read with `GET_DESCRIPTOR(0x22)`), keeps
  several devices addressed, never resets a port a HID device holds, queues each unit's reports, and exports the
  resource `DtvUSBHID` and `dtv_usb_hid_units/info/descriptor/register/unregister` for a kext. Seen under QEMU
  (`m27-mu-52`: keyboard and tablet bound, the injected reports delivered to the kext) and on the Pi 5 (a
  `045e:0745` keyboard bound on RP1's DWC3).
- **`kexts/DtvGraphics/DtvUSBHID.cpp`** (`a5e130b`): each unit becomes an IOHIDDevice with the device's own report
  descriptor; QEMU's absolute tablet goes through `DtvUSBHIDPointer`, an `IOHIDEventDriver` subclass that calls
  `dispatchAbsolutePointerEvent` (`dtvhid_ptr=2/3/0` as fallbacks). `m27-mu-52` had no event driver because
  `IOHIDDevice::_MatchPropertyTable` rejects a personality carrying `HIDDefaultBehavior` when the device has none
  (`reports/night-d2`, D2b): the personalities drop the key and the device sets it. In `m27-mu-54` the keyboard's
  `IOHIDEventDriver` and the tablet's `DtvUSBHIDPointer` attach, WindowServer adds their services, and an injected
  move gives `absolute pointer event 1 (x 16396, y 16404)` and takes the cursor out of its corner.
- **`tools/gpu/metal/DtvMetalDevice.m`** (`23599ff`): the `SIGTRAP` of `m27-mu-50`'s first WindowServer was the
  tolerant forwarder setting a return value for `-[DtvMetalTexture didModifyData]`, a `void` method (`brk #1` in
  CoreFoundation, `reports/night-a`): a return value is now set only for a non-void signature, and `didModifyData` is
  implemented; `copyFromBuffer:` refreshes a no-copy buffer from the caller's pages first (a client-storage texture
  stayed frozen as it was made); `dtvmetal_xrclamp=1` (opt-in) takes the negative and NaN half floats of an
  RGBA16Float upload as 0 — it fired in `m27-mu-52` and the Finder's Dock tile is still half black (Q180); the surface
  hash covers the whole row of an 8-byte-per-pixel surface. No WindowServer `SIGTRAP` in `m27-mu-52`.
- **`kexts/DtvGraphics/DtvMobileFramebuffer.cpp`** (`dae51cf`), all off by default: `dtvswapexact=1` completes at
  once a swap that presents nothing on layer 0 (as Apple's paravirtual display does), `dtvswapexact=2` keeps the
  engine and adds measurement lines (`reports/night-a`: our swap accounting is innocent of the stalls); `dtvfbpid=1`
  publishes `ProductID` as the 64-bit number `0x3141` (« A1 »): WindowServer's `Using Gestalt Model ID` 3 → 0
  (`m27-mu-52`), the display still `(primary, Unknown)`; `dtvfbuuid=2` publishes `IOMFBUUID` as a 36-character
  string plus a 128-byte `IODisplayEDID`: the panel is kept (`m27-mu-53`, unlike the 16-byte `dtvfbuuid=1`) and
  CoreAnimation takes our uuid, but MenuBarAgent refuses it as it refused the fallback (Q182).
- **The cursor plane, `dtvfbcursor=1`** (same file, commit `78ab3af`, prelink `g1-hq4`, Q184 answered): publishes
  `CursorPlane` = 1, completes cursor-only swaps at once, and blends layer 1's BGRA cursor over the console frame with
  a save-under, every console access one aligned 32-bit load or store — against the swap storm of `m27-mu-54`
  (42 060 full-frame swaps once a pointer exists). Its first form (`g1-hq3`) panicked `m27-mu-56` right after swap #2
  (`Unaligned kernel data abort`, esr `0x96000021`, a `memcpy` to the console's device memory at an unaligned
  address). With the fix, `m27-mu-58`: 0 panic, ~9 400 swaps at T+30, almost all cursor-only and completed at once,
  the desktop at T+40 (the Finder's bar, Dock 5 icons, the disk label), macOS's cursor following the injected move
  and the Dock's « Finder » label on hover.
- **Patch 0172** (`f208481`, kernel `w28`, ADR 0019, the Quarantine row of `docs/security-debt.md`): the Quarantine
  stand-in of 0115 answered `ENOPOLICY` to libquarantine's responsibility calls — tccd's call 182 for every TCC
  request (`(#103) Policy not found` 302 times from 67 processes in `m27-mu-52`) and WindowServer's call 180
  (`reports/night-q`); under `dtv_permissive=1` it now answers that a process is its own responsible process, in
  libquarantine's argument shapes only. In `m27-mu-54`: tccd's `#103` 302 → 206, and WallpaperAgent goes past TCC to
  its store, its override probe and its extension catalog (Q179).
- **`audiomxd` hidden in the recipe** (boot-arg only, from `m27-mu-54`, Q185):
  `dtvhidepath=/System/Library/CoreServices/UserAccountUpdater,/usr/libexec/audiomxd` (patch 0159) — before a console
  user exists `audiomxd` loops without pause on `No user logged in` (366 738 turns in `m27-mu-50`) and, when it starts
  during the first WindowServer's initialization, starves it on the one vCPU and decides the boot (`reports/night-a`,
  `night-a2`; Q183 updated).
- **`tools.adt` / `tools.payload pack --pcie-brcm`** (`4789576`): the `/arm-io/pcie2` node (`brcm,bcm2712-pcie`, the
  values of `bcm2712.dtsi:591-638`) that the import of 2026-12-11 had dropped; without it `DtvPCIe` says
  `no brcm,bcm2712-pcie node, off` on the board. Off by default, every existing tree byte-identical. Tests:
  `tests/test_adt.py`, `tests/test_payload.py`.
- **`HIL_JOURNAL.md`** (`32d496b`) **and `docs/facts.md`:** the first two bench runs of the macOS 27.2.1 set on the
  Pi 5 — `m27-desk-1` (the XNU banner of the macOS 27 kernel at +71.0 s, its console on HDMI, no PCIe node in the ADT)
  and `m27-desk-2` (PCIe2 at gen2 x4 with `pciex4_reset=0`, RP1 `chip_id 0x20001927`, the two DWC3 xHCI 1.10 with 3
  ports and 64 slots, a USB keyboard and the SSD found, the firmware honouring `ramfsaddr=0x10000000` for a 75 MB
  payload); five rows under « The macOS 27.2.1 set on the bench unit ». The root wait ends in a panic because the
  SSD does not hold the image: writing it is the author's step (Q186, answered in the entry above).
- **`docs/open-questions.md`:** Q179, Q180, Q182 and Q183 updated; Q184 (the cursor plane and the swap storm), Q185
  (`audiomxd`'s no-user loop and hiding it) and Q186 (the first macOS root on the board) opened.
- **Bench-side only** (not in the repository): the `gpu6` base (`gpu5` + the managed `com.apple.desktop.plist` with
  `override-picture-path`, `mission-apfs/gpu6/`) and the `gpu7c` base (`gpu6` + the DtvMetal bundle of `night-c` +
  `dtv`'s Dock preferences with `static-only = false` and three persistent apps, `mission-apfs/gpu7c/`); the kernels
  `w26` to `w28` and the prelinks `g1-z7`, `g1-hid1`, `g1-hid2`, `g1-hq2`, `g1-hq3`, `g1-hq4` (`g1-q1` and `g1-hq1`,
  with Apple's Quarantine and Sandbox rooted in, built and not bootable); `work/inject-e.sh`, `work/inject-e2.sh` and
  `work/fbshot.py`
  (criterion (e) and its full-size captures); the Pi 5 set builder `mission-apfs/pi5/mk-pi5-set.sh` (the loader with
  a 128 MiB payload cap, `ramfsaddr=0x10000000`, `pciex4_reset=0`, `--pcie-brcm`) and the SSD procedure
  `mission-apfs/pi5/WRITE-SSD.md`.
- **What failed:** `m27-mu-55` and `m27-mu-57` were stopped early (T+6, T+13) to free the QEMU slot for a newer
  prelink, with no result; `m27-mu-56` panicked in the first cursor plane (fixed, above); the keyboard's reports
  (Cmd-Space, letters) reach `handleReport` in `m27-mu-58` with no visible effect (no Spotlight); the managed preference is not seen as forced on 27.2.1 (`IS NOT forced`: ManagedClient never
  populates the MCX layer, `reports/night-b10`); WallpaperAgent's catalog walk launches its eleven extensions one
  after the other, 1 min 35 s to 3 min 45 s each, and the boot ended at six, none asked for content (Q179);
  `dtvfbuuid=2` keeps the panel but changes nothing for MenuBarAgent, and Spotlight was lost in `m27-mu-53` to a late
  session agent (Q182); with a pointer, WindowServer composed the cursor into full frames and starved the vCPU
  (`m27-mu-54`, Q184); Apple's Quarantine kext cannot replace our stand-in (it needs Apple's Sandbox, and both would
  panic on `EEXIST`, `reports/night-q`); the Finder's tile stays half black with `dtvmetal_xrclamp=1` and the disk
  icon's image is lost in every boot (Q180).

### The full desktop mission (2026-12-17, `m27-mu-38` to `m27-mu-49`, partial — the reproduction boot `m27-mu-50` is pending)

Twelve boots that tried to complete the `m27-mu-37` frame (wallpaper, menu bar right side, Dock background and
icons, « Macintosh HD » icon); the mission state and the worker reports are in the bench tree
(`~/dev/darwintv-apple/macos27/work/mission-apfs/`: `ETAT.md`, `reports/desk-a`/`desk-b`/`desk-c`/`desk-d`/`desk-r`,
`gpu4/RUN.md`, `gpu5/README.md`), the recipe and the per-boot table in `configs/macos-27/lab/README.md`. All the
code changes below are **uncommitted** at writing. One entry per change. **Outcome of the four criteria:
partial** — (a) wallpaper, (b) clock + Control Center, (c) Dock background + 3 icons: not reached; (d) the disk
icon's image seen once (`m27-mu-47` T+35) and not held. Milestones reached: the wallpaper extensions live
(Q179's crash fixed), the `gpu5` store is accepted, four cores start (Q181, in part), the `m27-mu-40` session
regression fixed. The reproduction boot `m27-mu-50`: not reproduced: the first WindowServer did not take its early exit (Q153's clientless countdown), died of `SIGTRAP` at T+20, and its successors never got a user session (no Dock, no Finder); from T+30 to T+50 the framebuffer is uniformly white (`surface 7 … written back: bytes on average 255 255 255 255`); 0 `Will Dim`, 0 loginwindow crash, 0 jetsam. The `m27-mu-49` recipe is not stable: whether the first WindowServer exits early decides the boot.

- **`tools.qemuboot --dtb-cpus N`** (Q181): the dumped machine DTB is dumped with `-cpu cortex-a76 -smp N` (file
  names get a `-cN` suffix) and the kernel line's `cpus=` is set to N; `--smp < --dtb-cpus` is refused; the default 1
  keeps the previous dump command, names and line byte for byte (8 new tests, 71 pass in `tests/test_qemuboot.py`).
  With it, `m27-mu-41`/`45`/`46` start all four cores (`DtvCPU: 4 of 4 CPUs running`).
- **xnu `iokit/Kernel/arm/DtvCPU.cpp`, the three SMP panics fixed** (macOS variant only; `unifdef
  -UDARWIN_TV_KEXT_ABI_MACOSX` of the file is identical to `HEAD`): `m27-mu-39` `processor_start failed: 5` — on
  BCM2712 the core is already booted at `ml_processor_register()` and `processor_start()` from a kext is the no-op
  alias returning KERN_FAILURE, so `startAll()` no longer calls it and skips the cores that did not come up
  (`w23`); `m27-mu-42`/`43` `the device tree names no PSCI conduit` — the `/psci` conduit is now looked up lazily
  and atomically (`dtv_psci_conduit_get()`, `w24`); `m27-mu-41` `Ticket spinlock … timeout` is the kernel's
  `ticket-lock` machine timeout under TCG, raised with `ml-timeout-lock-scale=100
  ml-timeout-ticket-lock-scale=100` (no code; the machine-timeout boot-args of `osfmk/kern/machine.c` are
  documented in the mission section of the lab README).
- **xnu `bsd/kern/amfi_static.c`, `dtvsbcheck=1`** (patch 0160, Q179; ADR 0019 row already in
  `docs/security-debt.md`): Sandbox call 2 — libxpc's `sandbox_check(getpid(), NULL, 1)`, the trap that killed the
  seven wallpaper `.appex` of `m27-mu-37` (`brk #1`, `Configuration error: XPC service requested sandbox, but is
  not sandboxed!`) — answers verdict 1 only for a process both entitled `com.apple.security.app-sandbox` and
  whose executable lies in an `.appex/` or `/XPCServices/` bundle, and only under `dtv_permissive=1` with
  `dtvsbcheck=1`. Measured in `m27-mu-40`: one `dtv: sandbox_check answered 1 …` line, 0 `dtv crash: Wallpaper*`;
  the unrestricted verdict (which stalled the session 33 min late, `reports/desk-r`) is why the path condition
  exists. In `m27-mu-47` the restricted verdict also removed the regression (Dock at T+20, not T+49). The
  wallpaper itself is still not rendered: `m27-mu-49` accepts the `gpu5` store (0 `Unable to read Index`) but
  the image extension never receives a content request (`Extension View Model Query` → `WallpaperExtensionError
  (3)`, `reports/desk-b`) — Q179's next experiment is the `override-picture-path` managed preference.
- **`kexts/DtvGraphics/DtvMobileFramebuffer.cpp`:** `ProductID`/`SerialNumber` 1 in `dtvAnnounceDisplayMode`
  (an identity ours to choose; cosmetic — the display uuid did not move in `m27-mu-40`), and the display identity
  `IOMFBUUID` (16 bytes, `d77d15b0-0001-4000-8000-000000000001`) under `dtvfbuuid=1` plus `DisplayContainerID`
  under `dtvfbcontainer=1` (Q182): CoreAnimation otherwise computes its own fallback uuid
  (`8859EB0C-…` in eleven boots) which `MenuBarAgent` refuses with `Unknown Display ID` ×26 per boot; with both
  properties set at once, WindowServer disables the panel and brings up a 1920×1080 virtual display instead
  (`m27-mu-44`/`45`), so the two boot-args are split in prelink `g1-z6`. **`m27-mu-48` closed the `IOMFBUUID`
  route:** `dtvfbuuid=1` alone (split `g1-z6`) still disables the panel (36 lines at 1920×1080, console frozen
  to T+30) — Q182 stays open; the final recipe (`m27-mu-49`, `g1-z6` with both gates off) keeps 1280×800.
- **`tools/gpu/metal/DtvMetalDevice.m` — `newTiledTextureWithBytesNoCopy:length:descriptor:offset:bytesPerRow:`**
  (Q180): CoreAnimation's bufferless « client storage texture » (the 64×64 desktop icon, lost at `nil client storage
  texture from buffer` in `m27-mu-37`) is now implemented over a no-copy buffer of the caller's pages
  (`DtvMetalDevice.m:2339-2367`). Proof in `m27-mu-47`: 0 `nil client storage texture` (2 in `m27-mu-37`) and
  `client storage texture 256x1 bpr 2048: …` — the path answers; the icon's image showed at T+35 but was lost at
  T+40 for the hash reason below.
- **`tools/gpu/metal/DtvMetalDevice.m`, `-[DtvMetalTexture copyFromBuffer:offset:bytesPerRow:]`:** the
  buffer→texture copy now hashes every word (`rw_bytes_hash_all`) instead of a sampled one (`rw_bytes_hash`) —
  in `m27-mu-47` the sampled hash missed the 64×64 icon's update at the window-11 recompose and the texture kept
  an empty first copy (`reports/desk-c`, « m27-mu-47 »). Bundle C3, staged by the `gpu5` pass; in `m27-mu-49` the
  label is drawn without the image (the icon's result on the `gpu5` base is not yet held past T+40).
- **Bench-side only** (not in the repository): the `gpu4` base (one guest pass laying the wallpaper store
  `Index.plist` → `Mac Blue.heic`, the per-user icon-store directories and the rebuilt arm64e `DtvMetal.bundle`,
  `gpu4/RUN.md`), the `gpu5` base (a clone of `gpu4` plus the pass `m27-gpu5-01`: a wallpaper store whose `Files`
  elements are dictionaries — `m27-mu-47` showed the agent decodes a dictionary there and rejects a string —
  with `relative` = `file:///System/Library/Desktop%20Pictures/Mac%20Blue.heic`, `com.apple.wallpaper.plist` with
  `SonomaFirstRunMigrationPerformed = true` / `StoreIndexMigrationVersion = 10` so the one-time Sonoma migration
  cannot overwrite the store again, and the DtvMetal bundle C3; `gpu5/README.md`, `gpu5/run-gpu5.sh`), the prelink
  builder `work/prelink/mkprelink.sh` (reproduces `g1-x.macho` at sha256 `daac0c06…` from `g1-x.json`, so
  `g1-z5`/`g1-z6` = kernel `w25` + the rebuilt kext), the measurement tool `work/deskcheck.py` (criteria a–d on
  the captures), and the harvest pitfall: use the full uuidtext store `work/uuidtext-27.2.1` (the `-apple` one
  has 3 entries and leaves the composed log full of `<compose failure [UUID]>`).
- **What failed:** four cores run stably after the `DtvCPU` fixes but the first WindowServer never exits and
  renders nothing (the single softpipe context serialized by `rw_pipe_lock`, `DtvMetalDevice.m:169-195`:
  command buffers of 161–288 s, `timed out fence`) — Q183 opened, the SMP route was set aside for this mission
  (`m27-mu-47` on one core). `dtvfbuuid=1` disables the panel even alone (`m27-mu-48`) — the `IOMFBUUID` route
  dropped, Q182 open. The `gpu4` wallpaper store was rejected (`Files[0]` must be a dictionary;
  `DecodingError.typeMismatch`, then rewritten to `Provider = default` by the Sonoma migration, `m27-mu-47`);
  the `gpu5` store is accepted (`m27-mu-49`: 0 `Unable to read Index`) but the extension walk fails
  (`WallpaperExtensionError (3)` after 2–4 min) and the desktop stays black — Q179's next experiment is
  `/Library/Managed Preferences/com.apple.desktop.plist` with `override-picture-path`. The final recipe is
  `m27-mu-49` (base `gpu5`, prelink `g1-z6`, `dtvsbcheck=1`, one core, 55 min); its reproduction on a new clone of
  `gpu5` is `m27-mu-50`: not reproduced: the first WindowServer did not take its early exit (Q153's clientless countdown), died of `SIGTRAP` at T+20, and its successors never got a user session (no Dock, no Finder); from T+30 to T+50 the framebuffer is uniformly white (`surface 7 … written back: bytes on average 255 255 255 255`); 0 `Will Dim`, 0 loginwindow crash, 0 jetsam. The `m27-mu-49` recipe is not stable: whether the first WindowServer exits early decides the boot.

### The first desktop (2026-12-17, branch `macos-27`, Q168 answered, QEMU only)

- **The first desktop of macOS 27.2.1 on our kernel is drawn** (`m27-mu-37`, base
  `base-27.2.1-gpt-gpu3.img`, kernel `w20`, prelink `g1-x`, 1280×800, one core, 3600 s): at T+55 min the
  framebuffer holds the Finder's menu bar, the « Macintosh HD » label and the Dock with the Finder and the
  Trash on a black background (capture `m27-mu-37-t055.png`, bench tree, outside the repository). The recipe
  is in `configs/macos-27/lab/README.md`. The chain of causes, each fixed and measured in one boot:
  - **vnodes and jetsam:** the `xsmall` board configuration caps the vnode pool at `CONFIG_VNODES=1024` and
    vnode jetsam killed daemons in a loop (388 `OS_REASON_JETSAM` code 3 in `m27-mu-30`); the new
    `tools.qemuboot --max-vnodes N` (→ `tools.payload pack --max-vnodes` → `/defaults/kern.maxvnodes`, read
    by `unix_startup.c` before its own cap) gives 132 096 and 0 jetsam (`m27-mu-31`).
  - **`UserAccountUpdater` waited forever:** `loginwindow` spawns it at the session switch and waits with
    `waitpid()` + `dispatch_semaphore_wait(DISPATCH_TIME_FOREVER)` (`reports/q168b`/`q168c`); its main thread
    sleeps in a `mach_msg2` receive in its last plug-in (`m27-mu-33`, dumped with the new patch 0158
    `dtvpanicname=`, `reports/q168d`). Patch **0159** `dtvhidepath=` (ADR 0019, row of
    `docs/security-debt.md`) answers `ENOENT` to the spawn and the Dock starts (`m27-mu-34`).
  - **WindowServer's color-matrix loop:** slot 343 `swap_set_color_matrix` answered the base class's
    `kIOReturnUnsupported`, retried at ~50 Hz (30 195 lines in `m27-mu-33`); the rebuilt `DtvMobileFramebuffer`
    keeps the matrix and answers success as `AppleParavirtDisplay` does: 5 lines, 567 presents in 60 min
    (`m27-mu-35`, prelink `g1-x`).
  - **`loginwindow` with Metal:** 2 crashes in `m27-mu-35`; `dtvmetal_procs=WindowServer` gives 0
    (`m27-mu-36`).
  - **display sleep:** the lab power/screen-saver preferences laid on Data by the `gpu3` guest pass keep the
    display awake (`m27-mu-36`: `Will Dim`/`Will Sleep`; `m27-mu-37`: none).
- **Patches 0158 and 0159 exported** (`darwintv-12377` `285c896` and `5478bd0`): `dtvpanicname=SUBSTR`
  filters the `dtvpanicall=1` dump to the tasks of that name and prints each user thread's user pc/lr/fp
  (0158); under `dtv_permissive=1`, `dtvhidepath=P1,P2` makes `posix_spawn()`/`execve()` of those exact paths
  answer `ENOENT` (0159, ADR 0019).
- **Still missing from the frame** (opened as Q179 to Q181): the wallpaper (the `WallpaperAerials`/`Dynamic`/
  `Gradient` extensions die of `SIGTRAP` in `libxpc _xpc_main+0x450`, `reports/q168f`), the Dock's background and
  the disk icon, and the guest still runs on one core (the loader's DTB describes only a `cpu@0` while QEMU
  starts four, `reports/q168e`).

### The screen first (2026-12-16 evening, branch `macos-27`, Q168)

- **G3 is set aside, the screen comes first:** the next goal is a visible result, WindowServer composing onto
  the framebuffer (Q168), then HID to the login window.
- **`DtvMobileFramebuffer` measures what it presents:** `dtvPresent` logs the surface's ID, its lock and
  unlock seeds and the number of non-black pixels among 1024 sampled (`present #N surface ID seed L/U … nonblack
  K/1024 sample 0xRRGGBB skipped M`, IOSurface's `getSurfaceID`, `getLockSeed`, `getUnlockSeed` of 27.2.1),
  and skips the copy of a frame whose surface, seeds and samples are unchanged. Measured with prelink `g1-u`
  (`m27-mu-29`): 11 160 presents, all `nonblack 0/1024`, 11 137 copies skipped — the black is in what
  CoreAnimation renders, not in the copy (`m27-mu-22`: 16 020 frames copied; `m27-mu-28`, 35 min: black, no
  session, `SecurityAgent` refused the front).

### The relaunch of 2026-12-16: the iSC container on a GPT disk — M2, M3 and M4 passed, the per-bit half of G3 measured to its walls (branch `macos-27`, ADR 0023, QEMU only)

- **The wall of `mount-phase-1` is crossed (M2, `m27-mu-04` and `m27-mu-06`):** the disassembly of 27.2.1's
  `apfs_boot_util` shows `mount_phase_one` mounts xART (role `0x100`, `/System/Volumes/xarts`) unconditionally
  and aborts if it fails, ignoring FactoryLogs, iSC Preboot and Hardware; the iSC is an `AppleAPFSContainer` on
  a GPT partition of type `69646961-6700-11AA-AA11-00306543ECAC` (the iBoot System Container, Q169 and Q170
  answered). The lab now gives the disk a real iSC: `base-27.2.1-gpt.img` — p1 the iSC with a volume whose xART
  role is set offline by `tools.rootimage/apfsrole`, p2 our container, built by `tools.rootimage/gptdisk.py`.
  The kernel reads the GPT (`IOGUIDPartitionScheme`, `Container@2`), the guest sees `"Role" = ("xART")`,
  `"RoleValue" = 256`, and the multiuser boot mounts xART then Data, with no panic in 12 min, `loginwindow`
  alive, Data at `/System/Volumes/Data` (`m27-mu-06`).
- **M3 passed (`m27-mu-04`):** `fipspost_post:229: all tests PASSED (1313 ms)`, 24 PASSED, 0 FAILED, in the
  multiuser boot under `dtvpacpager=1`.
- **Two more walls passed on the way to M2:** `tzinit` (`/private/var/db/timezone`, from the Data template
  `/System/Library/Templates/Data`, copied by `pax -rw -pe -k` after `cp -Rpn` died on SIGSYS in `_fchflagsat+0x8`
  — syscall 214 `fchflagsat`, `nosys` in `xnu-12377`, proved on `chflags` in `m27-gpu-02`; the preceding
  `dtv quarantine: cp op 82` line was a coincidence, `m27-tpl-01`/`m27-tpl-02`; patch 0152 adds
  syscall 214 in kernel `w12`, **exercised and proved in the guest in `m27-fcf-01` (kernel `w14`, tag
  `pass=FCHFLAGSAT-CHECK`): `chflags uchg` → 0 with `uchg` in `ls -lO`, `chflags nouchg` → 0, `cp -Rpn` of
  `/Library/GPUBundles` → 0, `chflags -R restricted` → 0 with `restricted` on `DtvMetal.bundle`, no
  SIGSYS**), then opendirectoryd (`/Local/Default`
  users/groups, owners from the template via `owners-data-dirs.tsv`, `m27-mu-05`/`m27-own-01`).
- **G3, bit by bit, to its walls (`m27-g3-05` to `m27-g3-14`):** `/options` + the NVRAM image in the ADT start
  AppleImage4 (`m27-g3-09`, Q171 answered; the NVRAM image is required or the boot panics
  `IONVRAMCHRPHandler creation failed`); with bit 8 the lockdown of `__PLK_DATA_CONST`/`__DATA_CONST` is
  deferred to just before `launchd` and Apple's own AMFI policy registers (`m27-g3-11`, Q172's state; our
  `mac_dtv_amfi` stand-in is off under the same bit); the trust cache runtime moved after Apple's AMFI comes
  up (`m27-g3-14`) and the AMFI kext then faults on our xnu-8796 trust cache (Q173, then answered, below).
  `libignition` blocks when AppleImage4 runs (`m27-g3-10`, Q174, then answered, below).
- **G3 complete, evening of 2026-12-16 (`m27-g3-16` to `m27-g3-22`, `m27-mu-14` to `m27-mu-18`):** Q173 is
  answered (kernels `w13`/`w15`, patch 0156): query types 0 to 3 are passed to Apple's AMFI in
  `bsd/kern/kern_trustcache.c` and `osfmk/arm/pmap/pmap.c` — the AMFI of 27.2.1 asks a type 3 the KDK header
  ignores — and `m27-g3-22` (kernel `w16`, `dtvapplesec=14`) prints `loaded external trust cache module: 0`,
  `__PLK_DATA_CONST and __DATA_CONST read-only now, before launchd`, and `dtv: trust cache query type 3 passed
  to Apple's AMFI (ADR 0023)` (`m27-g3-19` to `m27-g3-21`, kernel `w14`, had answered `invalid query type: 3`
  themselves). Q174 is answered (`reports/q174`, bench tree): `libignition` is linked into `/usr/lib/dyld`
  and makes a single `sysctlbyname("security.mac.img4.ignition_blob")` before its first step; AppleImage4
  registers the OID but publishes the 132-byte blob only with an iBoot manifest, its `start` stops at `root
  power domain not yet available: 19`, and its handler would wait forever (`lck_mtx_gate_wait` with no
  deadline, then `while (!flag) IOSleep(1)`). Provisional patch 0154 (kernel `w16`,
  `bsd/kern/kern_newsysctl.c` `name2oid()`, a row of `docs/security-debt.md`) hides the one name under
  `dtv_permissive=1` and `dtvignitionblob=0` (default): `m27-g3-22` prints
  `dtv: security.mac.img4.ignition_blob hidden: …` then `libignition: 1: ignition blob not available`. **G3's
  kernel half is complete in single-user** (`m27-g3-22`, `w16`, mask 14, `dtvpanicall=1`): root mounted, trust
  cache up, both static segments read-only again before `launchd`, `libignition` through (steps `hello`,
  `preboot`, `cryptex1 sniff: ignition failed: 8` as without G3), `launchd` `hello`, `*** Single-user boot ***`.
  **G3 multi-user (`dtvapplesec=15`) is proved to `loginwindow`** (`m27-mu-17`, kernel `w17`, prelink `g1-r`):
  `loginwindow[106]` spawned 11:37:52, alive at `launchd`'s last line 11:51:25 (13 min 33 s), probe pass
  `20261216T194308Z` reports pid 106 `etime 08:27`. Under the same mask `WindowServer` (uid 88) crashed in a
  loop in `m27-mu-16` (9 times in 200 s, SIGSEGV `far 0x10` in `_work_interval_instance_alloc+0x4c` ← SkyLight
  `_SLXServer+0x440`, after `priv_check_cred(PRIV_WORK_INTERVAL)`): Apple's AMFI 27.2.1 has **no** `mpo_priv_grant`
  — on macOS the grant of `com.apple.private.kernel.work-interval` lives in Apple's `sandbox` kext
  (`reports/g3-privgrant`, bench tree) — and our grant lived in our AMFI policy, which bit 8 turns off.
  Provisional patch 0155 (kernel `w18`, `bsd/kern/amfi_static.c`) carries `mpo_priv_grant` on our Sandbox policy
  and reads the entitlement through `IOCurrentTaskHasEntitlement`; **proved and reproduced**: `m27-mu-18` (kernel
  `w18`, mask 15) prints `dtv: privilege 1008 granted to WindowServer by com.apple.private.kernel.work-interval`,
  then `dtvmetal[WindowServer 108]` and `[208]`; probe pass: `loginwindow` pid 105 `etime 11:22`, `WindowServer` pid
  208 `etime 08:56`, no exit, no crash. Reproduced in `m27-mu-22` (`WindowServer[210]` from 12:27:03, alive
  14 min 45 s at `launchd`'s last line 12:41:48; `loginwindow[105]` 17 min 18 s; 247 `dtvmetal` lines);
  non-regression without G3 on the same kernel `w18` in `m27-mu-20`. **WindowServer under full G3, with Metal:
  proved.** **Q177 answered** — the root-mount race is a deadlock in the `IOBSD` matching pass: APFS's
  `is_arv_enabled()`, at the iSC container's start, waits `resourceMatching("IOBSD")` with no timeout **while
  holding APFS's global mutex**, and the `IOResources` pass triggered by `IOBSD` starts its candidates (all of
  null score, catalog order) `AppleMobileFileIntegrity`, then `com_apple_filesystems_apfs` (whose `start` →
  `apfs_sysctl_register` takes that mutex), `IOSurfaceRoot`, `AppleImage4`…; under G3 the AMFI and AppleImage4
  of Apple lengthen the pass, and if the container takes the mutex before APFS's `start` the cycle closes
  (`!BSD`, `Still waiting for root device`, panic `Failed to mount root device` in `m27-g3-16/17/18`,
  `m27-mu-14/15/19/21`). Settled by the `dtvpanicall=1` dump of `m27-mu-19` (50 threads, patch 0153 in `w17`;
  `reports/q177/RAPPORT.md`, bench tree). **No kernel patch for Q177: the fix is the order of the pass** — the new
  `tools.prelink --probe-score BUNDLE_ID:IOClass=N` poses `IOProbeScore` in one personality (IOKit sorts the
  candidates by descending score); prelink `g1-t` = `g1-s` + `--probe-score
  com.apple.filesystems.apfs:com_apple_filesystems_apfs=1000`. **Measured:** before, 4 G3 multiuser boots of 8
  blocked (`m27-mu-14`, `15`, `19`, `21`); after, `m27-mu-23` to `m27-mu-27`: root mounted **5 of 5**,
  `apfs_sysctl_register` before `is_arv_enabled` in all five, 4 reaching `loginwindow` with the grant and
  `DtvMetal`. The fifth (`m27-mu-24`) panicked **after** the root mount on `Non-monotonic time: last_dispatch …
  @sched_prim.c:813`, a first in the lab's logs, while the host ran a prelink and tests: **Q178 opened** (watch;
  hypothesis: host load with `-smp 4`).
- **`tools.prelink --probe-score BUNDLE_ID:IOClass=N`** (2026-12-16, for Q177): poses `IOProbeScore = N` in
  that one personality of the emitted `__PRELINK_INFO` (repeatable; a triple that matches no personality is an
  error, like `--drop-personality`), so IOKit sorts the candidates of one matching pass by descending probe
  score. Six tests in `tests/test_prelink_probe_score.py`, the report key `probe_scores`.
- **M4 proved and reproduced (`m27-mu-12`, `m27-mu-13`, Q175 answered):** Metal 27.2.1 discovers
  `IOServiceMatching("IOAccelerator")` → `MetalPluginName` → `_gpu_bundle_find_trusted`
  (`/Library/GPUBundles/<name>.bundle` then `/System/Library/Extensions`) and requires
  `rootless_check_trusted_class(path, "KernelExtensionManagement")` via `__mac_syscall("Sandbox", 2)`
  (`security/mac_dtv_rootless.c`); our silent "not trusted" answer kept Metal from trying the bundle
  (`m27-mu-08`, `m27-mu-09`). With kernel `w12` (patch 0151, row in `docs/security-debt.md`), under
  `dtv_permissive_on()`, paths under `/Library/GPUBundles/` or `/System/Volumes/Data/Library/GPUBundles/` answer
  trusted (`dtv: rootless KernelExtensionManagement answered trusted for /Library/GPUBundles (ADR 0019)`). On
  `base-27.2.1-gpt-gpu2.img` (`DtvMetal.bundle` in `/Library/GPUBundles`, `libdtv-air` in `/usr/local/lib`,
  1280×800, `dtvmetal_software=1 dtvmetal_generic=1 dtvmetal_fc=1`), `DtvMetal` loads in `WindowServer` and
  compiles CoreAnimation pipelines on softpipe (`com.apple.coreanimation.PBGRA_…`: `fixed_vert_lph_*` +
  `fixed_frag_lph_cpf`, specialised): in `m27-mu-12` `WindowServer[108]` exits 0 after 59 s (Q153),
  `WindowServer[206]` lives 11 min 05 s (315 `dtvmetal` lines with 108) and `loginwindow[105]` 13 min 32 s, with
  no exit and no `dtv crash`; reproduced in `m27-mu-13` (18 min: `WindowServer[108]` then `[233]`, 90 `dtvmetal`
  lines each; probe `20261216T182428Z`: `loginwindow` pid 104 `etime 07:07`, `WindowServer` pid 233 `etime 03:59`;
  at `launchd`'s last line, 12 min 22 s and 15 min 32 s, no exit or crash). The screen stays **black** (all zeroes
  at RAM-file offset `0x23f000000 − 0x40000000 = 0x1ff000000`, Q176 partially answered, `qemufb read` not fixed
  yet; Q168 remains open).
- **Committed on 2026-12-16:** the kernel changes as patches 0148-0157 (`darwintv-12377` `c78b2a9..77f95f6`: the deferred
  lockdown and the AMFI wait, `mac_dtv_amfi` off under bit 8, the early trust cache runtime with deferred
  interface checks and static cache load, `mac_dtv_rootless` approving `/Library/GPUBundles` under
  `dtv_permissive`, syscall 214 `fchflagsat`, `dtvpanicall=1` (its first draft fixed in `w17`), the
  `security.mac.img4.ignition_blob` OID hidden under `dtv_permissive` (0154), `mpo_priv_grant` carried by our
  Sandbox policy (0155), trust-cache query types 0 to 3 passed to Apple's AMFI (0156), and `dtvpanicafter=N` (0157);
  kernels w7-w18, prelinks g1-h to g1-t) and the
  host tools `tools/rootimage/gptdisk.py`, `tools/rootimage/apfsrole.py`, `tools/adt/nvram.py` with their tests.
  The lab scripts of the relaunch stay in the bench tree (`work/mission-apfs/`, `work/`), cited in
  `configs/macos-27/lab/README.md`.

### The volume group of APFS, the wall of `mount-phase-1`, the `dtvapplesec` mask (2026-12-16, branch `macos-27`, ADR 0023, M1 and the per-bit half of G3)

- **Reached under QEMU (`m27-vg-08`, `m27-g3-01` to `m27-g3-04`, `m27-mp-04`):** the System and Data volumes of
  the 27.2.1 restore image are one APFS volume group, bound in the guest by our user client's
  `methodContainerVolumeGroupAdd` (selector 41) and checked file by file on the host — and Apple's own corecrypto
  kext starts in our prelinked kernel, its FIPS self-test too, the boot reaching the shell with no `-2074`.
- **The volume group (M1, `m27-vg-08`):** `scripts/apfs-guest-pass.sh` clones the image (`cp -c`), stages
  `dtv-apfsvg` into `Preboot/<GROUP>/dtv/`, runs `getrole 0`/`getrole 1` (roles 1 and 64), `vgadd` (`kr=0x0`,
  group UUID `2729E29D-DF02-4E4B-89CF-6E5159EA36B6` — the group takes the Data volume's UUID), the `chown`s of the
  36 manifest paths and the Preboot group directory, then `halt`. The check reads the result back with
  `diskutil mount readOnly -mountOptions owners`; all 36 entries are as asked (`/Applications`, `/Users`,
  `/private`, `/Library`, `/System/Library/*`, `/usr/local` at `0:0 0755`; the account's tree at `501:20`; the
  kext's cache and `com.apple.SetupAssistant.plist` at `0:0`). Without `-mountOptions owners` the check is a lie:
  APFS mounts `noowners` and every file reports the mounting user.
- **M2 is blocked, and the log says where:** `launchd`'s boot task `mount-phase-1` (`/sbin/mount -P 1`, Apple's
  `apfs_boot_mount`) mounts Preboot, then fails on the Update volume at role `c0` (ignored) and dies on the xART
  volume: `get_apfs_node:351: Timed out waiting for node with role 5 on
  69646961-6700-11AA-AA11-00306543ECAC`, `mount_by_role:409: failed to get path for role 256 on iSC`, then
  `SIGABRT` and a kernel panic on the boot task's failure (`m27-mu-01` to `m27-mu-03`). The registry of a boot
  says the volumes *are* published with their roles (`Role` `("System")`/`("Data")`, `RoleValue` `1`/`64`,
  `m27-mp-04`), so the step needs the internal storage controller's APFS partition, not the root device (Q169,
  Q170).
- **The `dtvapplesec=` mask, bit by bit (patch 0147):** bit 1 lets corecrypto's kext start — its FIPS
  self-test runs in the prelinked image and the boot goes on (`m27-g3-01`); bit 2 lets AppleImage4's kext start,
  which registers its policy and then takes a null read (`m27-g3-02`); bit 8 makes both AMFI stand-ins stand down
  and Apple's own start then faults in the kernel's static region (`m27-g3-03`, Q172); bit 4 alone panics
  `image4 interface not available` in the trust cache's runtime (`m27-g3-04`, Q173). The full G3 gate stays open:
  it needs the multiuser boot that M2 blocks.
- **Also in the tree:** `CONFIG_FIRMLINKS=1` for the macOS variant only (patch 0146) — without it the
  guest's mount of Data panicked on `vnode_setasfirmlink`'s `ENOTSUP` (`m27-vg-04`); `/chosen/osenvironment = main`
  in `tools/adt`'s list for Apple's kexts (it removes `hw.osenvironment`'s `EINVAL` lines, nothing else).

### Apple's whole system on APFS boots to a shell, the PAC traps down by 99.7% (2026-12-15, branch `macos-27`, ADR 0023, gates G1 and G2)

- **Reached under QEMU, in single-user mode (`m27-g1-07`, `m27-g2-01`):** Apple's APFS mounts the System volume of
  the 27.2.1 restore image, unmodified, read-only, from our virtio disk (`DtvVirtioBlock`, a kext of ours),
  `launchd` mounts Preboot, dyld maps the shared cache of the OS cryptex, and the shell answers: `sw_vers` gives
  27.2.1 (26B131). With `dtvpacpager=1` (patch 0143) the first report of the trap counters gives 5,402 PAC traps
  against 1,925,072 without it, the disk keeping Apple's bytes. Data is not mounted yet (no volume group), so the
  boot stops at single-user.
- **What it took:** the virtio-mmio register table of `DtvVirtioBlock` set to the specification's modern layout
  (the features were refused, `m27-g1-02`) and the capacity read in two 32-bit words under `ConfigGeneration`;
  patch 0144, the unsealed System volume mounted with `rootauth=0` and `CSR_ALLOW_UNAUTHENTICATED_ROOT` (a row of
  the security debt; `m27-g1-03` panicked); patch 0145, macOS's Preboot path for the shared cache (`m27-g1-05`);
  the Preboot volume's group directory, which libignition opens, now made by `scripts/mkapfs-macos.sh`
  (`apfsdisk volume-uuid`, key `preboot_group_uuid`).
- **Read along the way:** Apple's Sandbox cannot be a root while our stand-ins run: its start calls Apple's AMFI,
  which registers the AMFI interface our stand-in already holds ("AppleMobileFileIntegrity interface already set",
  `m27-g1-01`); the G1 prelink leaves Sandbox and Quarantine out.

### macOS 27's login completed, the Sandbox stand-in's extensions, the display that slept (2026-12-15, branch
`macos-27`, L9's eighth increment)

- **Reached under QEMU (`m27-b79` to `m27-b87`):** `WindowServer` keeps one pid for the whole boot with `-debug`
  (Q153), the screen saver's timer is disarmed and `loginwindow` no longer dies on the lock screen (Q163, Q167's
  first half). `containermanagerd` answers its clients once the configuration plists of `ContainerManagerCommon`
  are in the root (Q164, `823f532`). The kernel's policy named "Sandbox" is a stand-in that answered `ENOENT` to the
  issue of an extension, then to its consumption: patches 0135 (`93bc7c2`) and 0136 (`7e579b5`) answer both with a
  token of ours under the permissive profile (ADR 0019, two rows of the security debt; Q166). From `m27-b83` the
  automatic login goes to the end and the session of uid 501 opens; from `m27-b84` the root is 500 MiB larger and
  the boot's unified log is whole. `xprotectd`, `nsurlsessiond` and `coreduetd` no longer loop (Q165). From
  `m27-b85` the wallpaper's agent starts with the session and from `m27-b86` it lives to the end of the boot, the
  services the session asks for answer (linkd, dmd, FileProvider, fontd), and the Dock finds its design library.
  From `m27-b87` the root holds the 33 fonts of a Latin desktop, ExtensionKit's extension points, the models of
  `dmd` and the directories of the four frameworks of the icons: `Finder` no longer dies on a font, `dmd` and
  `iconservicesagent` no longer abort, and the five agents and `WindowServer` keep one pid without a crash record.
  **B1 to B4 of the desktop are still open:** the verifier answers `not-desktop`; under TCG the session's agents
  have not drawn by T+35 (`m27-b87`), the bands of the Dock and a line of text being the most drawn so far
  (`m27-b84` to `m27-b86`, Q168). **The work is paused since 2026-12-15 (`NEXT_TASK.md`).**
- **Read along the way:** `copyinstr` of this xnu stores through its last argument before anything else (the first
  kernel of 0136 panicked in `m27-b82`); SkyLight's display power policy sleeps the display ten minutes after the
  last input (Q167); the closure follows code, so a framework's `Resources` are not in the root unless a tree asks
  for them (ContainerManagerCommon, CoreDuet, PeopleSuggester, CoreUI, ExtensionFoundation, the fonts, the extension
  points, the icons' frameworks).
- **Lab workarounds, each a boot tag:** `windowserver-debug.edits` (`wsdebug=NO-COUNTDOWN-LAB`), `prefs/`
  (`screensaver=OFF-LAB`, `displaysleep=OFF-LAB`), `xprotectd.edits` (`xprotectd=NO-RELAUNCH-LAB`, a row of the
  security debt), `nsurlsessiond.edits` (`nsurlsessiond=THROTTLED-LAB`), the trees of `include-trees.txt`
  (`coreduet=TREES-LAB`, `cmconfig=TREES-LAB`, `peoplesuggester=TREES-LAB`), the session probe without the images of
  `opendirectoryd` and with `df` (`odimages=OFF-DF-LAB`), the root's size (`rootsize=10400M-LAB`),
  `wallpaperagent.edits` (`wallpaperagent=RUNATLOAD-LAB`), the trees of CoreUI and ExtensionFoundation
  (`designlib=TREES-LAB`), the five LaunchAgents (`agents=LINKD-USERACTIVITYD-DMD-FILEPROVIDER-FONTD-LAB`),
  `fonts.txt` (`fonts=LATIN-33-LAB`), the extension points and `DeviceManagement` (`appexpt=TREES-LAB`,
  `dmd=TREES-LAB`) and the four frameworks of the icons (`icons=TREES-LAB`).

### macOS 27's first session of a user, and what keeps the desktop from drawing (2026-12-15, branch `macos-27`, L9's
sixth and seventh increments)

- **Reached under QEMU (`m27-b76`, `m27-b77`, `m27-b78`):** Q157 is answered: with three words of the recipe in the
  PlistFile module of Open Directory (`sepguard.edits`, under `dtv_permissive=1`) `opendirectoryd` survives the
  verification of the password. Q160's cause: the lab root had 12 of the 40 home folders a Mac's Data volume holds
  for its system accounts, and a daemon without a home exits before it answers, which left ASL's synchronous
  MessageTracer call without a reply and `loginwindow` on ASL's lock; with the 28 folders (`68345f5`) and the
  account's `Library/Keychains` (`a0abf4d`), `m27-b77` opens the session of uid 501. Q162: `Dock`, `AirPlayXPChelper`
  and `analyticsd` aborted on libxpc's code requirement check because no policy named "AMFI" answered
  `__mac_syscall`; patch 0134 (`ae17e6b`) stands in, and in `m27-b78` `Dock`, `Finder`, `SystemUIServer` and
  `ControlCenter` run for the whole session with one pid each. **B1 to B4 of the desktop are still open:** the frame
  stays black, `WallpaperAgent` exits with 1 (Q164), and the screen saver's idle timer locks the session after
  twenty minutes without input (Q163).
- **Read in `m27-b78`:** `SkyLight` arms its 5 s countdown only without `-debug` (Q153's lever, `windowserver-debug.edits`);
  `loginwindow` takes the idle time from `com.apple.screensaver` and arms no timer for 0; a daemon left out of the
  image moves its loop to its client (`cloudd` retried `nsurlsessiond` 8161 times); Q165 lists the daemons launchd
  relaunches on this root and what each lacks.
- **Lab workarounds, each a boot tag:** `push-off.edits` (`7341edd`: `apsd`, `mobileactivationd`), `loops-off.edits`
  (`66bcc1c`, `a6b5cbd`: `contextstored`, `airportd`, `digest-service`), `windowserver-debug.edits` (`a6b5cbd`),
  `prefs/` (`a6b5cbd`, the screen saver off); patch 0134 and the SEP guard are rows of the security debt.
- **Tools:** `tools.rootimage.plistedit` appends to an array (`append`, `28a427f`).

### macOS 27's login window: the agent Apple signed, an account, an automatic login that verifies its password
(2026-12-14/15, branch `macos-27`, L9's third to fifth increments)

- **Reached under QEMU (`m27-b65` to `m27-b74`):** `storagekitd` initialises its manager, `loginwindow` starts
  `SecurityAgent` (Q146), the agent finds AppKit's resources (Q150), `authd` accepts the agent and `authorizationhost`
  because the recipe keeps Apple's signature on their three trees (Q151), `AppSSODaemon` no longer aborts (Q152:
  `/chosen/boot-uuid` in the payload, `tools.qemuboot --boot-uuid`), the login screen finds SF Symbols (Q154), and the
  agent tries the automatic login: `authorizationhost` verifies the password of `dtv` ("Authentication succeeded").
  **No session opens yet:** `opendirectoryd` dies once of SIGSEGV in every boot that reaches the mechanism (Q157) and
  the agent then dies in the avatar of the user list (Q158).
- **Read in `m27-b75`:** Q157's cause. The daemon dies the moment a password is verified: on a root that is not
  APFS the SecureToken context of the PlistFile module is NULL ("SecureTokens are not supported for
  '/private/var/db/dslocal/nodes/Default' (root_device), requires APFS") and the module's
  `_sepCredential_list_credentials` ends with a tail call on it without a NULL check; PAM answers 10002 and the
  automatic login loses its reply. The kernel's exec loads the arm64e slice of subtype 2 of a universal file, never
  its `arm64e.x1` slice: a reading tool that took the last arm64 slice had hidden three real frames.
- **Added:** `--code-edits` in `scripts/mkroot-macos.sh`, `tools.rootimage/codeedit.py` and
  `configs/macos-27/lab/sepguard.edits` (`9dd240a`): a lab workaround of Q157 (tag
  `sepcredentials=NULL-GUARD-LAB`), three instruction words written by the recipe between the rewrite and the
  signature, only where Apple's words are as the file says; the password is verified as Apple's code verifies it.
  To measure in `m27-b76`. The avatar's five trees do not lift Q158: in `m27-b75` the agent dies of the same
  SIGSEGV four seconds after the user list, after AvatarKit's "Shared cache is not writable" and
  "`perAppCacheIsWriteable` failed".
- **Added:** patch 0133 — with `dtvsha3=1`, `eor3`, `bcax`, `rax1` and `xar` of FEAT_SHA3 are emulated at EL0 on a
  core without the feature (QEMU's `cortex-a76`; whether the Pi 5's A76 has it is Q102). `SecurityAgent` of 27.2.1
  died of SIGILL on `eor3.16b` in `vImage` (Q155).
- **Added:** patch 0132 — with `dtvexit0=1` the exits of status 0 are traced for `dtvexit` and `dtvtrace`: the early
  `exit(0)` of `WindowServer` is SkyLight's own five-second countdown (Q153, open: B3 wants one pid).
- **Added:** `--apple-signed` in `scripts/mkroot-macos.sh` and `configs/macos-27/apple-signed-trees.txt` (`6028155`,
  `064421f`); `tools.qemuboot --boot-uuid` (`1a4c116`); `tools.payload pack --boot-uuid` and
  `scripts/mkcard-macos.sh --boot-uuid` (`d4de5b4`).
- **Changed:** `configs/macos-27/include-trees.txt` names more directories whose code is in the dyld cache and whose
  `Resources` are not: the AccountPolicy helper, `AccountPolicy.framework` (the authentication allowed, as on the
  13.5 route), AppKit and seventeen frameworks the agent links (`f19a0c7`), `Cocoa`, `DiskManagement` and
  `StorageKit` (`190ab93`), `SFSymbols.framework` with the two `CoreGlyphs` links (`edd62fc`), and the avatar's five
  trees, `AvatarKit`, `AvatarKitContent`, `VFX`, `VFXAssets`, `VFXBase` (`f658198`).
- **Added:** `configs/macos-27/lab/logs-dirs.txt` and `logs-owners.tsv`: the Data template's directories under
  `/Library/Logs` and `/Library/CoreAnalytics` in the lab root (`1b23579`); the lab README's merge commands read with
  `grep -h` (`5c5e27b`, with a test).
- **Fixed:** the session probe wrote one pass per boot from `m27-b70` to `m27-b74`, cut after `vm_stat`, because
  `sysctl hw.memsize vm.swapusage` never returns (Q156): the summary of the watched processes now comes before the
  measures, which are limited to five seconds each, and the probe writes the images mapped in `opendirectoryd`
  (`4367f0f`).

### macOS 27's first kernel: `xnu-12377.121.6` to the `launchd` of macOS 27.2.1 (2026-12-13, branch `macos-27`)

- **Reached under QEMU (L9, `m27-b61`):** the route's first frames — `WindowServer` presents through
  `DtvMobileFramebuffer` (#1 to #18900 in 660 s) and no longer aborts. Q144 answered: QuartzCore asserted
  "metallib_url != nil" (`ogl_metal.mm`:4076) because its `default.metallib` was not in the root; the recipe's
  `configs/macos-27/include-trees.txt` now carries `QuartzCore.framework/` and `MetalPerformanceShaders.framework/`,
  and the lab line the 13.5 route's `dtvmetal_software=1 dtvmetal_generic=1 dtvmetal_fc=1`.
- **Reached under QEMU (`m27-b63`, `m27-b64`):** `loginwindow` passes AppKit's appearances (`SystemAppearance.bundle`
  in `include-trees.txt`; Q145 opens on what it waits for next), and `IOTimeSyncClockManager` registers (Q141
  answered).
- **Added:** `DtvNullEthernet`, a third class of `kexts/DtvGraphics` — an `IOEthernetController` with no device behind
  it, a locally administered MAC (`dtvether_mac=`), `kIONetworkFeatureNoBSDWait`; `tools.kexthdr generate
  --pure-name SLOT=SYMBOL` (tests in `tests/test_kexthdr.py`) for a pure slot no Apple subclass implements.
- **Reached under QEMU (L9, resumed, `m27-b57` to `m27-b60`):** the check-ins to the launchd services are
  accepted again — patch 0131 (macOS variant, under `dtv_permissive=1`, ADR 0019: `mach_port_is_connection_for_service`
  answers "nothing to check" while no Sandbox message filter is registered) gives 0 bogus check-ins, 0 handshake
  failures and "Handshake successful with 105" (`m27-b59`, `m27-b60`); Q140 and Q142 answered, the lab workaround
  `membership-off.edits` removed. `WindowServer` reaches "initialization complete", activates the Metal
  compositor (`DtvMetal`) and calls `swap_begin_gated` four times — the route's first swaps — but submits none
  and aborts on its own HID services (Q144). The boot's `os_log` is read after the boot (Q143).
- **Added:** `scripts/harvest-boot.sh` with `python -m tools.qemuboot harvest|logarchive` (tests
  `tests/test_qemuboot_harvest.py`) and patch 0130 (`dtv_mock_rw=1`, QEMU only: the RAM disk is written in place
  in QEMU's RAM file, and the host reads the root the guest wrote — as a `.logarchive` for `log show --archive`);
  `python -m tools.uuidtext build|lookup` (tests `tests/test_uuidtext.py`), which generates the unified log's
  format-string store from macOS's own files (on `m27-b57`'s archive, the uncomposed messages fall from 735738 to
  1928); `tools.rootimage.plistedit` with `scripts/mkroot-macos.sh --plist-edit`/`--owners` (tests
  `tests/test_rootimage_plistedit.py`) and the lab inputs of `configs/macos-27/lab/`: no root image is changed by
  hand any more.
- **Changed:** the prelink closure of `kexts/README.md` adds `--root com.apple.plugin.IOgPTPPlugin` (33 modules,
  0 unresolved) — `IOTimeSyncDaemonService` lives in that plug-in, not in `IOTimeSyncFamily` (Q141's first cause).
- **Reached under QEMU (L9, first increment):** 27.2.1's graphics families, `IOTimeSyncFamily` and our
  `DtvGraphics` (ported to 27's collection) load and start under our kernel with no panic, and `WindowServer` opens
  our display and reads its mode (`m27-b52`); it then waits on `runningboardd`. Two lab workarounds made that boot
  (Q140, `opendirectoryd`'s membership; Q141, TimeSync's clock manager); neither is in the recipe.
- **Paused (L9):** `WindowServer` then waits on RunningBoard's handshake (Q142), and no way to read the daemons'
  `os_log` works yet (Q143); the next session starts with the logs and one hypothesis common to Q140 and Q142.
- **Added:** `tools.prelink --data-word` (a word of `__text` read as data, copied unchanged); patch 0129 (twelve
  kernel names 27.2.1's kexts bind that xnu-12377 has not, as stand-ins that answer as an absent feature).
- **Changed:** `kexts/DtvGraphics` targets macOS 27.2.1's collection (slots and offsets read again;
  `tools/kexthdr check` 0 mismatches); `scripts/build-kext.sh` passes `-DPRIVATE`; patch 0105 quotes the path of
  the `*at` calls; `configs/macos-27` carries the sandbox profiles and `/bin/sh`.
- **Reached under QEMU:** our patched `xnu-12377.121.6` mounts a macOS 27.2.1 root (the restore RAM disk's
  tree, rewritten for no PAC, on HFS+) and starts its `launchd`, which runs its boot tasks and spawns
  `syslogd` and `restored_external` (`m27-a5`). Note:
  [docs/research/2026-12-13-macos-27-first-kernel.md](docs/research/2026-12-13-macos-27-first-kernel.md).
- **Changed:** the patch series is rebased onto `xnu-12377.121.6` (clone branch `darwintv-12377`): 104
  patches carried under their numbers, 15 not carried (their reasons in `docs/patches.md`), and new
  patches 0120 to 0124 (the published pmap's missing prototype, a SHA-512 of the kernel's own,
  `security.mac.lockdown_mode_state_public`, `sb` at EL0, the whole user space of the pmaps in the variant).
  `scripts/build-xnu.sh`, `scripts/xnu/deps.sh`, `scripts/fetch-xnu.sh` and the Makefile's `XNU_VERSION`
  target `xnu-12377.121.6`, with a platform switch (MacOSX for Apple's configurations, iPhoneOS for ours)
  and stand-ins for the headers only the KDK ships; its dependencies live in `third_party/xnu-deps-12377`.
- **Added:** `python -m tools.pacstrip.cache --layout` and an extended `--census`
  (`tools/pacstrip/census.py`) for macOS 27's cache of 80 files and slide info 5; the reader, the rewrite
  and `tools.pacstrip.codesign` work on that layout (a copy of macOS 27.0.1's cache rewritten and re-hashed).
- **Fixed:** `tools.qemuboot`'s kernel window left out the top GiB of the guest's RAM (Q134).
- **Reached under QEMU, on 27.2.1's system volume** (after the author allowed the AEA key, Q132): a root made
  by `scripts/mkroot-macos.sh` from the decrypted system volume and cryptex; `dyld` maps 27.2.1's 7.18 GiB
  cache in the variant's 8 GiB region, `launchd` lives (`m27-b4`), every boot task passes, and the core
  daemons run for 15 minutes with no panic (`m27-b11`). New patches 0125 (8 GiB shared region), 0126 (16 GiB
  of kernel address space for zones), 0127 (authenticated pointers of the cache slid without ptrauth); 0124
  now gives the whole 39-bit user space of BCM2712's pmaps. Questions Q137 to Q139.
- **Fixed:** the intermittent "thread_invoke: preemption_level 1" panic (Q138): patch 0036's kernel PRNG
  took a mutex where `xnu-12377` draws random numbers with preemption disabled; it now takes a spinlock with
  interrupts masked. Patch 0128 makes a panic print the panicking thread's backtrace; the dormant stand-in of
  0087 calls `ipc_port_alloc()` with `xnu-12377`'s prototype.
- **Added:** `tools.rootimage.datatemplate` (the Data template's files, the local directory node and
  `/etc/master.passwd` as reconstructions, Q139, and the `/sbin/mount` stand-in) and
  `configs/macos-27/launchagents.txt` (20 LaunchAgents of a session): the root of `m27-b27` is made by the
  repository's tools alone and behaves as the lab's. The agents wait for a session (`WindowServer`).
- **Changed:** patch 0128 prints the panic backtrace only with `dtvcrash=1`; without it the panic path is
  Apple's (`m27-b25`, `m27-b26`; a row of `docs/security-debt.md`).
- **Added:** `tools.rootimage.closure --also-root --cache` (lot L8, second increment): the SystemOS cryptex's
  files beside the volume's, and every listed Mach-O's dylib dependencies the dyld cache does not hold. With
  them and `configs/macos-27`'s new trees (ICU, AccountPolicy, the login chain), every account lookup answers,
  the ten `exit(78)` services spawn and `loginwindow` stays up (`m27-b24`; `/etc/master.passwd`, like the
  local node, is a reconstruction, Q139). The next wall is `WindowServer`.
- **Added:** `tools.rootimage.closure` (the files a root needs for its launchd services) and
  `configs/macos-27/` (lot L8, first increment): with all LaunchDaemons' programs and bundles, 69 services
  run (`m27-b19`).
- **Measured:** macOS 27.0.1's cache asks for 6.90 GiB of shared region (7.40 with its slide) against
  `xnu-12377`'s 6 GiB, and the variant's region is to grow to 8 GiB (Q133); the instructions the A76
  lacks, counted; Apple's published VMAPPLE configuration compiles but does not link without the KDK's
  binary library; 27.2.1's system volume and cache are AEA-encrypted (Q132: the author allowed the key).

### The 13.5 route frozen, the next route opened (2026-12-13)

- **Decided:** [ADR 0022](docs/decisions/0022-macos-27-on-xnu-12377-on-a-branch.md) — the 13.5 route frozen at
  its QEMU state (tag `macos-13.5-frozen`); the next route is macOS 27.2.1 on `xnu-12377.121.6`, on the branch
  `macos-27`; points 1 to 4 of ADR 0021 amended. The analysis behind it:
  `docs/research/2026-12-13-next-route-macos-27.md`.
- **Removed:** patch 0112, by its revert, patch 0119 (its row of `docs/security-debt.md` raised; the session
  still opens without it, `m5-v27a`; the default build 0148 unchanged against `kernel.default-0140`); the
  tvOS-only Metal build (`scripts/build-metal.sh`, its test, `tools/gpu/metal/Info.plist` and the triangle
  test); the old bench scripts (`publish-netboot.sh`, `flash-payload.sh`, `power-cycle.sh`,
  `serial-capture.sh`) and the Makefile targets `publish-netboot` and `hw-smoke`; `scripts/build-loader.sh`;
  `configs/pi5/config-payload.txt`, `configs/pi5/eeprom-netboot.conf`; `.env.example`.
- **Changed:** the tvOS route's pages moved to `docs/archive/`, with the `NEXT_TASK.md` boxes of 2026-12-11 to
  2026-12-13; ADR 0003 and ADR 0011 superseded by ADR 0016; `docs/ipsw.md` rewritten for macOS 13.5's
  restore image; the bench pages point at `hil_tools`; `README.md`, `STATUS.md`, `ROADMAP.md`,
  `ARCHITECTURE.md`, `docs/ai-handoff.md`, `docs/index.md` and `NEXT_TASK.md` describe the freeze; ADR 0019's
  status says it is implemented.
- **Fixed:** `README.md` and `docs/ai-handoff.md` no longer say that no security subsystem is made permissive
  (ADR 0019 does, each relaxation listed); `THIRD_PARTY_LICENSES.md` and `NOTICE` state what is imported from
  HakiOS (its MIT licence reproduced), Mesa and Apple's msdosfs; `tools/gpu/air/air_metal.h` carries its notice;
  the links to `Vincas94/darwintv` are gone from `pyproject.toml` and the docs, and `CITATION.cff` credits
  DarwinTV as a reference.

### Mission 3, the open session (2026-12-13, QEMU only)

- **Added:** `tools.rootimage.account` (with its tests) and `configs/macos-account.conf`, writing the lab
  account `dtv` (a dslocal record, a home folder, automatic login through `com.apple.loginwindow.plist` and
  `/private/etc/kcpassword`) via `scripts/mkroot-macos.sh --account` (Q124; row in `docs/security-debt.md`);
  the Data template `System/Library/Templates/Data` as an overlay source of the recipe, after the OS volume;
  the `AccountPolicy.framework` bundle tree added with `--account`; patch 0116 (the macOS variant's Sandbox
  stand-in publishes `security.mac.sandbox.sentinel`; not a relaxation, no row of `docs/security-debt.md`).
- **Fixed:** securityd's MDS — every atomic write of Security.framework failed for want of the sandbox sentinel
  (`_amkrtemp` returns NULL with ENOENT without `security.mac.sandbox.sentinel`), securityd aborted at start
  with `load cssm failed: -2147414013/-1`; with patch 0116, 0 crashes (`m5-v25n`). The login chain's walls:
  Open Directory's refusal without the AccountPolicy helper (`m5-v25c` to `m5-v25d`), the system keychain
  check (`/usr/libexec/security-checksystem` and its four programs, `m5-v25o` to `m5-v25p`), PAM's modules
  and `pam.d` (`m5-v25p`).
- **Result:** the user `dtv` logged in, the frame showing the Finder's menu bar, the startup volume's label
  "DarwinTV" on the desktop and a Finder alert (`m5-v25u`; image `root-mac-v52.img`, kernel `kext-0139a.macho`;
  Q124 answered, Q125 and Q126 opened; the PNG stays outside the repository). Dock and ControlCenter still loop
  on SIGTRAP.
- **Fixed:** `WindowServer`'s abort and then SIGSEGV in MetalPerformanceShaders once the Dock is alive: the
  whole `MetalPerformanceShaders.framework` tree of the OS volume in the image (its `default.metallib` files are
  not in the dyld cache), and `DtvMetalCommandBuffer` declaring `MTLCommandBuffer` at load time so MPS accepts
  our command buffers (`m5-v25v` to `m5-v25y`; Q125 answered).
- **Result:** `m5-v25y` — no `WindowServer` crash and no exit in 7 minutes, 10,020 presents, and the Dock drawn
  (Finder's menu bar, ControlCenter's clock, the pointer, the Dock with "?" placeholders for the default Dock
  apps; image `root-mac-v54.img`, kernel `kext-0139a.macho`; Q125 answered, Q127 opened; the PNG stays outside
  the repository).
- **Fixed:** patch 0117, `dtv_disk_strategy()` in `bsd/dev/dtv_disk.c`: a direct transfer of the cluster
  layer (B_PHYS on a B_CLUSTER buffer with a UPL and a data pointer of 0) was sent to `copyout()` at
  address 0, so every uncached read (`F_NOCACHE`) that missed the page cache failed with EFAULT — the
  code-signature checks of Security.framework among them, so no code signature of the root validated,
  VideoToolbox found no HEVC decoder in the software plug-in and the HEIC desktop picture decoded black;
  now only a buffer without a UPL takes the bounce path. With it, uncached reads, signature checks and
  the software HEVC decode work (`m5-v26o`); the driver is shared by both builds (default 0142: 5,815
  exported names, empty diff against `kernel.default-0140`, same size; not a relaxation, no row of
  `docs/security-debt.md`).
- **Result:** `m5-v26u` — the Ventura desktop picture drawn by the Dock on screen about eight minutes
  after boot, with the translucent menu bar tinted by it, the Finder alert with its text, the Dock with
  its icons ("?" for the default apps the image lacks) and its translucent bar, ControlCenter's menu
  extras and clock; no panic in 18 minutes (kernel `kext-0141a.macho`, image `root-mac-v54.img` with
  `VCPHEVC.bundle`, the trustd agent plist, the power-management plist and the Dock's jetsam limit raised to
  1024 MB; Q127 answered, Q128 and Q129 opened; the PNG stays outside the repository).
- **Added:** the options `sleep_disabled` / `--sleep-disabled` and `utc_time` / `--utc-time` / `--host-time`
  of `tools.adt` (`build_adt`), `tools.payload` (`pack`), `tools.qemuboot` and `scripts/mkcard-macos.sh`
  (with their tests), writing `/defaults/sleep-disabled` and `/chosen/dtv-boot-utc` in the payload's ADT
  on request, off by default; `/defaults` is now one node of the tree.
- **Fixed:** the sleep panic of every long boot (Q128): on these boards there is no `IOCPU` object (the
  prelinker drops the `AppleARMPlatform:AppleARMCPU` personalities), so `IOCPUSleepKernel()` halted a null
  `bootCPU` and the kernel aborted; with `/defaults/sleep-disabled`, `checkSystemSleepAllowed()` refuses
  every system sleep. ControlCenter's trap in the open session (Q129): its Wi-Fi scanning animation indexed
  its frames with a negative number before 2001, the guest's clock being at 1969-12-31 (no `IORTC`); patch
  0118 starts the calendar at `/chosen/dtv-boot-utc`, the host's time when the payload was packed.
- **Result:** `m5-v26v` — booted with `--sleep-disabled --host-time` (kernel `kext-0143a.macho`, variant
  0143 = patches through 0118; image `root-mac-v54.img` without the power-management plist), 18 minutes
  with no "IOCPUSleepKernel", no "PM notification timeout", no panic, launchd's logs dated 2026-12-13, the
  menu bar's clock at 08:02, ControlCenter not trapping once (50 traps in `m5-v26u`), the desktop picture,
  the Finder alert and the Dock on screen; Q128 and Q129 answered (the PNG stays outside the repository).
- **Fixed:** the crash-looping daemons of the open session (Q123) and geod, by image changes only (listed in
  the path file `paths-login.txt`, outside the repository): the LaunchAgents `com.apple.secinitd` and
  `com.apple.containermanagerd` (geod's SIGTRAP in `libsystem_secinit.dylib` under libSystem's initializer — a
  sandboxed app asks `com.apple.secinitd` for its profile and is stopped on purpose when the lookup or the
  reply fails), `/usr/share/langid/langid.inv` (mDNSResponder's SIGABRT in `liblangid.dylib`'s
  `langid_env_create`, reached from `CFStringTokenizerCreate`), `/Library/CoreAnalytics` from Apple's Data
  template (analyticsd's SIGSEGV, `pathCATasking` nil), and `/private/var/db/CoreDuet` plus
  `System/Library/PrivateFrameworks/PeopleSuggester.framework` (coreduetd's SIGABRT on a nil path in
  `-[NSURL initFileURLWithPath:]` from PeopleSuggester's missing resources).
- **Result:** `m5-v26z` — 15 minutes with no crash of geod, coreduetd, mDNSResponder or analyticsd (in
  `m5-v26v`, 18 minutes: 64, 61 and 56 crash lines for the last three and 12 geod traps; about 60 crashes each
  in 25 minutes in `m5-v23y`), one crash of UpdateSettingsTool, no panic (kernel `kext-0143a.macho`, image
  `root-mac-v54.img` changed in place, booted with `--sleep-disabled --host-time`; Q123 answered, Q130
  opened: jetsam kills daemons and the Dock in loops under memory pressure).

### Mission 3, the login chain (2026-12-13, QEMU only)

- **Added:** `tools.pacstrip.codesign` (the page hashes of the rewritten cache, called by
  `scripts/mkroot-macos.sh` after corecrypto; Q120 answered); `tools.rootimage.owners` (Apple's owners and
  modes into the root image, offline, with its `manifest` subcommand; called by `scripts/mkroot-macos.sh` after
  the overlay, which refuses to run when Apple's OS volume is not mounted with owners on); patch 0115, a stand-in
  for macOS's `Quarantine` MAC policy under ADR 0019 (row in `docs/security-debt.md`);
  `configs/macos-root/private/var/db/com.apple.xpc.launchd/disabled.plist` (ReportCrash off, Q123).
- **Changed:** `com.darwintv.librarycaches` (numeric ids; creates `/Library/Caches` `0:80 1777` and the IconServices
  store `240:80 0711`, logs to `/private/var/log/com.darwintv.librarycaches.log`).
- **Fixed:** `DtvMobileFramebuffer::swap_begin_gated` no longer cancels the retire timer of a swap in flight (a swap
  queued within 16 ms of the previous one left that one in flight for ever and SkyLight found the display "stuck");
  it also logs the swaps it takes (the first 24, then one in 60).
- **Result:** loginwindow's panel in QEMU's frame (`m5-v24n`; image `root-mac-v39.img`, kernel `kext-0137e.macho`;
  Q121 answered). Patch 0112 is dormant since the cache re-hash (`m5-v23w`, `m5-v24j`).

### Mission 3, the display through our own kext (2026-12-12, night)

- Patch 0110: the macOS variant leaves out the tvOS display stand-ins `DtvFramebuffer` (class
  `IOMobileFramebuffer`) and `DtvScaler` (class `AppleM2ScalerCSCDriver`) and their personalities; the
  default build is unchanged (5,815 names, same size).
- `tools.prelink` refuses a closure module that defines a metaclass the kernel already defines
  (`--allow-class-collision` emits anyway; report keys `class_collisions`, `class_collision_scope`), and
  `--kernel-symbols` gives it the unstripped kernel of the same link (`LC_UUID` checked). Nine tests.
- **J1 (`m5-v22a`):** the families' closure loads and starts on the variant, and the metaclasses of
  `IOMobileFramebufferLegacy`, `IOMobileFramebuffer` and `IOGPU` are registered, no panic.
- Patch 0111 answers Q114: the macOS variant lets a task set its own role, as macOS does. `WindowServer`
  sets `TASK_GRAPHICS_SERVER`, SkyLight's session block then gets its `MPO_TG_BLOCK_TRACKING` port, and the
  freed session it faulted on is gone (`m5-v22b`). Read statically in SkyLight by an Opus sub-agent.
- ADR 0020: our kexts are built here, linked by `ld -kext` at addresses `tools.prelink` plans, and
  placed by it; Apple's classes are declared by a header generated at build time.
- **J2 and J3:** `kexts/DtvGraphics` (`DtvMetalAccelerator` under `IOAccelerator`, `DtvMobileFramebuffer` under
  `IOMobileFramebufferLegacy`), `scripts/build-kext.sh`, `make kext`; the kext loads the families as its libraries
  (`m5-v22c`) and `WindowServer` opens Apple's user client on our display (`m5-v22d`).
- `DtvMetal.bundle` and `libdtv-air.dylib` for the macOS guest (arm64e, `build-metal-macos.sh`,
  `build-mesa.sh --macos-guest`); Metal accepts the device and `WindowServer` stays alive (`m5-v22e`).
- Patch 0112 (ADR 0019): `csops` answers the entitlements of a process that lost `CS_VALID`; its row in
  `docs/security-debt.md`.
- **J4 (`m5-v22s`):** WindowServer's boot progress screen in QEMU's frame, through Apple's `IOMobileFramebufferLegacy`,
  our `DtvMobileFramebuffer` and our Metal device (`softpipe`). Patches 0113 (a 32-bit page shift truncated pages above
  4 GiB) and 0114 (a backtrace in the illegal-PA panic); the display's stubs answer as `AppleParavirtDisplay`'s; the
  guest's Mesa and Metal bundle built for the A76 (`-mcpu=cortex-a76+pauth`); the root image gains AppKit's resources,
  base fonts, `libobjc-trampolines.dylib` and `.AppleSetupDone`.
- `docs/research/2026-12-12-macos-display-supervisor.md`.

### Mission 2, the display through Apple's families (2026-12-12, evening)

- `tools.prelink --drop-personality BUNDLE_ID:IOClass`: one IOKit personality out of the emitted
  `__PRELINK_INFO`, the module's code and symbols kept; a pair that matches nothing is an error. Two
  tests in `tests/test_prelink_emit.py`, the report key `dropped_personalities`.
- The families' closure (`IOGPUFamily`, `IOMobileGraphicsFamily`, `IOSurface`, `IOHIDFamily`, HFS+) is
  prelinked from `kc-vma2.bin`: 28 modules, 0 unresolved, 34,272 branches, 67,443 PAC words.
- Patch 0106 extended: `com.apple.driver.AppleMobileFileIntegrity` joins the permissive
  profile, after `m5-v21c` showed its `mac_policy_conf` written into a `__DATA_CONST` this kernel
  protects before any kext starts.
- Patch 0109, diagnostics of the macOS variant: `dtvkexts=1` names every module of a prelinked
  collection as it is created and every start with its result, and `dtvkextspike=1` starts by hand a
  kext whose personalities match nothing (`OSKext::startIdentifierForDiagnostics`).
- What the diagnostics measured: the two display families are loaded and **never started** (28 modules
  and 7 kernel interfaces created, 15 started, 13 not), so no `IOMobileFramebuffer` and no `IOGPU`
  service exists and `WindowServer` still dies at Q114's site; `IOMobileFramebufferLegacy`'s 447-slot
  vtable and its nine pure virtuals read out of the collection for the driver that comes next.
- `docs/research/2026-12-12-macos-display-mission.md`.

### Mission WindowServer, first session (2026-12-12)

- Patches 0101 (macOS's rootless check answered from `SF_RESTRICTED`, ADR 0017), 0102 (audit in the macOS variant),
  0103 (`dtvexit=` diagnostic), 0104 (macOS's userland file-system options in the variant).
- `tools/rootimage/restrict.py` and `scripts/mkroot-macos.sh --restrict-system`: `SF_RESTRICTED` on the system tree
  of an unmounted image; the fingerprint says whether it is set.
- `tools/qemuboot`: the RAM disk is withheld again when QEMU's tree has no `reserved-memory` node; two faults of
  `patch_dts` fixed (6 GiB ramdisk node).
- Apple's `IOSurface` prelinked alone on the macOS variant after the author's answer to Q112 (ADR 0018's amendment):
  `IOSurfaceRoot` registers in the guest, no client yet.
- `tools.qemuboot --machine-identifier`: the payload's ADT carries `/chosen/unique-chip-id` and `chip-id`; Q113's
  cause (`gethostuuid` waiting on `IOPlatformUUID`) found with it.
- ADR 0019, the permissive development profile, as a project rule (`AGENTS.md`), with `docs/security-debt.md`; no
  relaxation implemented yet.
- ADR 0017, ADR 0018 (the author's choice for the display), the state of the art and `prior-art.yaml` (written in a
  side session), Q112, Q113.

### Mission WindowServer, second session (2026-12-12, evening)

- The port guard that killed `WindowServer` and other daemons decoded (`EXC_GUARD`, namespace 23,
  `kGUARD_EXC_IMMOVABLE`, the task's own `ipc_control_port_options`); `ipc_control_port_options=0` lifts it, a new
  row of `docs/security-debt.md`.
- Proposed patch 0108: the static AMFI answers `mpo_priv_grant` from the entitlement of the calling process, so a
  uid 88 `WindowServer` gets `PRIV_WORK_INTERVAL` (`com.apple.private.kernel.work-interval`); before it, the process
  kept the NULL handle of `work_interval_create` and died at `work_interval_instance_alloc`.
- Proposed patch 0105: `dtvtrace=` prints its ring at a fault as well as at a failed `exit()`; `dtvcrashscan=` reads
  the heap of a process that dies of `SIGABRT`. Proposed patch 0106: the permissive profile of ADR 0019 (corecrypto,
  `AppleImage4`). Proposed patch 0107: the display user client logs what a client asks of it.
- `configs/macos-root/.../com.darwintv.usertemp.plist`: the reproducible repair of wall 1 (the per-user
  temporary tree of `/var/folders/zz` left world-writable before `WindowServer` starts), laid in by
  `scripts/mkroot-macos.sh --extra configs/macos-root`.
- `WindowServer` now opens our display and drives `DtvFramebuffer` (509 `dtv fb:` lines over 59 openings in
  `m5-v19p`), and dies in SkyLight's own display set-up: `SkyLight+0x319a28`, `far 0x4b`, `x0 == 0x33`, the same
  fault 21 times of 25. No drawing: the frame holds the kernel console's text (`work/m5-v19p-fb.png`).
- Q114 to Q117; facts on the work-interval privilege, the guard, the object graph and the selectors of the display
  user client; `docs/research/2026-12-12-macos-boot-mission.md` extended.

### Imported (2026-12-11)

- darwin-pi5 was **imported on 2026-12-11 from DarwinTV at commit `4b3aaca`**, in a single commit
  with a fresh history: neither a fork nor a filtered copy of the branch that carried both routes
  ([ADR 0016](docs/decisions/0016-a-repository-for-the-macos-route.md)). DarwinTV, the tvOS 16.6
  port on the same Raspberry Pi 5, is paused, not abandoned, and keeps the whole history.
- **What came:** the board's platform as it was — the loader, the kernel patches 0001 to 0097,
  the drivers, the GPU through Mesa (`tools/gpu`), QEMU, the card and payload tools, the
  prelinker, the bench tools, the tests — and the notes and decisions, as history.
- **What stayed in DarwinTV:** the tvOS root's tooling and its how-to, the bench journal before
  2026-12-11, the tvOS missions, and Q40.
- DarwinTV's changelog before the import is in DarwinTV's archive.

### The macOS route, mission M5 (2026-12-11)

- **Added:** `tools/qemuboot` (the QEMU runner of the macOS route: provenance header, `--fb`, a boot-log
  report); `tools/rootimage/{neutralise,neutralise_image,overlay,corecrypto}.py` and
  `scripts/mkroot-macos.sh` (ADR 0015's one switch, Apple's programs overlaid onto a new volume,
  corecrypto's bytes put back in the rewritten cache); `configs/macos-root` (LaunchDaemons of ours that
  report on the console); `tools/prelink` shared `__PLK_LINKEDIT`, `--rewrite-pac` and direct-branch
  relocation; kernel patches 0098 (quota in the macOS variant), 0099 (the EL0 `ldraa` fallback), 0100
  (`IOPOL_SCOPE_DARWIN_BG`).
- **Fixed:** `tools/pacstrip` rewrote `ldraa`/`ldrab` with the scaled offset copied as bytes since M2, and
  missed the pre-indexed forms; its tests had the same error. Re-signing Apple's programs now keeps their
  entitlements and identifier, not the signature flags.
- **Result:** the gate of M4 is passed under QEMU; the multi-user boot runs past `EndpointSecurity`
  to 57 services and holds ten minutes. Not done: `WindowServer` (blocked behind `notifyd`), the board.
  See [the M5 note](docs/research/2026-12-11-m5-macos-beyond-endpointsecurity.md).

### The macOS route before the import (M0 to M4)

- **2026-12-09 — the report** ([docs/research/2026-12-09-real-macos-on-pi5.md](docs/research/2026-12-09-real-macos-on-pi5.md)):
  a real macOS on the Pi 5 is possible; PAC is the central wall, crossable only by rewriting
  Apple's arm64e code, and macOS 13.5 is the least walled target because its kernel source is the
  tree this project already builds.
- **2026-12-10, M0** ([docs/research/2026-12-10-m0-first-attempt.md](docs/research/2026-12-10-m0-first-attempt.md)):
  `tools/pacstrip` reproduces the report's counts on the three 13.5 binaries; patches 0082–0084
  let the kernel grade arm64e and emulate the leftover PAC encodings; a rewritten `/bin/ls` is
  accepted and the rewritten dyld runs under QEMU (S1, S2 passed, S3 blocked).
- **2026-12-10, M1** ([docs/research/2026-12-10-m1-shared-cache-and-launchd.md](docs/research/2026-12-10-m1-shared-cache-and-launchd.md)):
  the 13.5 dyld shared cache rewritten in place (13,630,305 PAC encodings, audit at zero) and
  mapped by the kernel; `/bin/ls` of macOS 13.5 prints and exits 0; Apple's `/sbin/launchd` of
  13.5 is pid 1 and gives a root shell.
- **2026-12-10, M2** ([docs/research/2026-12-10-m2-multiuser.md](docs/research/2026-12-10-m2-multiuser.md)):
  without `-s`, `launchd` runs eleven boot tasks and panics at `fips`.
- **2026-12-10, M2r, the review** ([docs/research/2026-12-10-m2r-review.md](docs/research/2026-12-10-m2r-review.md)):
  the FIPS failure was the rewrite, measured this time (`fipspost_post_integrity` passes in
  2 ms on Apple's own corecrypto text, patches 0091 and 0092); the wall moved to
  `EndpointSecurity`; the tvOS root still boots at its G1b point.
- **2026-12-11, M3** ([docs/research/2026-12-11-m3-macos-card.md](docs/research/2026-12-11-m3-macos-card.md),
  [bench procedure](docs/research/2026-12-11-m3-bench-procedure.md)): Q106 closed (`serial=` is a
  mask, the bench's line is `serial=3`); patch 0093 ends the `IODTResolveAddressCell` walk on a
  null parent; `tools/cardimage` and `scripts/mkcard-macos.sh` write the card of macOS; on the
  board at 05:52 a root of macOS 13.5 out of the card to `-sh-3.2#`, and at 06:13 the multi-user
  boot ran twenty boot tasks and stopped at `EndpointSecurity`.
- **2026-12-11, the review of M3**: the 151 `_RESERVED*` slots are macOS's vtable ABI, the
  seventeen entry points an export patch and two shims, `availability.pl` was in the bench's
  overlay SDK; Q107 now names road (a′).
- **2026-12-11, M4** ([docs/research/2026-12-11-m4-macos-kext-abi.md](docs/research/2026-12-11-m4-macos-kext-abi.md)):
  Q108 closed (`dtv_cow=1 dtv_root_rw=1` decide the mount's writability, and the boot ends at
  `keybag`, not `fsck`); a kernel build variant at the macOS kext ABI (`DTV_KEXT_ABI_MACOSX=1`,
  patches 0095–0097) boots under QEMU to a shell; `tools/prelink/` is written (the
  `EndpointSecurity` closure: 18,088 sites, 0 unresolved) and its gate — macOS's own HFS+ on the
  padded kernel — is not passed (the closure's shared `__LINKEDIT` is not placed in
  `__PLK_LINKEDIT`; 15 quota names unresolved).
- **2026-12-11, two kernel roads** ([docs/research/2026-12-11-two-kernel-roads.md](docs/research/2026-12-11-two-kernel-roads.md)):
  Apple's binary `vma2` kernel against our source-built XNU, the `VMAPPLE` middle road the tree
  already holds, and the resilient path to a graphical macOS (measure past `EndpointSecurity`,
  `WindowServer` on the Metal device, the durable road, then the exit of ADR 0015).
- **2026-12-11, ADR 0015** ([docs/decisions/0015-endpointsecurity-boot-task-neutralised-locally.md](docs/decisions/0015-endpointsecurity-boot-task-neutralised-locally.md)):
  on the macOS route, the `EndpointSecurity` boot task may be neutralised locally, reversibly and
  visibly, until the durable road (a′) replaces it; no stand-in, no AMFI or Sandbox loaded or made
  permissive.
