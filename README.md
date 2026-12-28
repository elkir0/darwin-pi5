<div align="center">
  <img src="assets/logo.svg" alt="darwin-pi5 logo" width="110">
  <h1>darwin-pi5</h1>
  <p><strong>macOS on a Raspberry Pi 5, on a kernel you can read, change and build.</strong></p>
  <p>
    <a href="#why-a-kernel-from-source">Why a kernel from source</a> ·
    <a href="#what-works">What works</a> ·
    <a href="#pi-companion">Pi Companion</a> ·
    <a href="#which-project-is-for-you">Compare</a> ·
    <a href="#try-it">Try it</a> ·
    <a href="#questions">Questions</a> ·
    <a href="docs/">Docs</a>
  </p>
  <img src="docs/assets/demo.webp" width="860" alt="The macOS 27.2.1 desktop of a Raspberry Pi 5: a Terminal that says Raspberry Pi 5 Model B, Broadcom BCM2712 and System Integrity Protection enabled, then Visual Studio Code, WebGL in Chrome, a film in Safari and in VLC, Pi Companion with its switches, and Chess">
  <p><sub>Filmed on the HDMI output of a Pi 5 with 4 GB. The waits are cut; the 3D scene and the film run at their own speed.</sub></p>
  <p>
    <a href="https://github.com/elkir0/darwin-pi5/releases/tag/v0.1.0-beta.2"><img alt="status: Beta 02" src="https://img.shields.io/badge/status-Beta%2002-2ea44f"></a>
    <img alt="license" src="https://img.shields.io/badge/license-MIT%20%2B%20APSL--2.0-blue">
    <img alt="platform" src="https://img.shields.io/badge/platform-Raspberry%20Pi%205-c51a4a">
    <img alt="XNU" src="https://img.shields.io/badge/XNU-xnu--12377.121.6-lightgrey">
  </p>
</div>

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/assets/readme/overview-dark.webp">
  <img src="docs/assets/readme/overview-light.webp" alt="A kernel built from source: Apple's XNU and 241 patches. 56 of 59 security checks answer as on a Mac. 60 images a second of WebGL on the Pi's own GPU. 4 GB are enough. WPA3 Wi-Fi, a Bluetooth speaker, a Magic Mouse, and films by the Pi's HEVC decoder.">
</picture>

darwin-pi5 starts macOS 27.2.1 on a Raspberry Pi 5, without a virtual machine. Its kernel is not Apple's binary: it is Apple's published
XNU source with 241 patches, compiled on a Mac in a couple of minutes. System Integrity Protection, the Sandbox and the code signing
checks stay on ([the test](tools/bench/secparity/README.md)). It gets no security updates, and has run on one board only.

To our knowledge, it is the first macOS desktop on a Raspberry Pi 5 over a kernel built from source.
If you know of an earlier one, open an issue and this sentence will change.

> [!WARNING]
> A beta, run on one board. **[Beta 02](https://github.com/elkir0/darwin-pi5/releases/tag/v0.1.0-beta.2) has the installer.** Some of macOS's
> protections are still lifted ([the list](docs/security-debt.md)) and it gets no security updates: use a board that holds
> nothing you care about, and no Apple account or password of yours.

## Why a kernel from source

Two other projects run macOS on a Pi 5 by adapting the kernel that Apple ships, a program without its source. This one compiles
the kernel instead ([the story, with its surprises](docs/articles/a-kernel-for-macos-27.md)). It is a longer road, since Apple has not published macOS 27's kernel: the newest source,
`xnu-12377.121.6`, is of the macOS 26 generation, and has to be taught what macOS 27 asks of it. What it gives back:

| You can… | An example from here |
|---|---|
| **find a fault and mend it where it is** | the Pi stopped for good once 2 GB of memory were in use; macOS now [swaps to the disk as on a Mac](docs/patches.md), encrypted, a few patches later, in one night |
| **turn on what was left out** | Notepad Next needed System V semaphores: a line of the kernel's configuration |
| **keep Apple's security** | the kernel gives Apple's security modules what they expect, so System Integrity Protection stays on |
| **follow the hardware** | the four cores, the GPU, the HEVC decoder, PCIe and USB have their code [in the open](patches/), one change a patch |
| **know why** | our second screen took the Dock from the first; the reason was the order in which the kernel lists its services, and the repair [a function of a few lines](patches/) |
| **bend one rule, not all of them** | macOS's protection stays on, and yet the forty services that cannot serve here may rest ([Pi Companion](#pi-companion)) |
| **learn and try** | add a `printf`, build, start: the kernel's own words come out on the serial port |

The kernel also carries what the Pi lacks: Apple's pointer authentication, which its processor does not have, is taken out of each
page as it is read, after its signature was checked
([how](docs/decisions/0023-whole-system-on-apfs-apple-security-pac-after-validation.md)). No fork and no binary: the
patches apply to Apple's tag with `git am`.

## What works

- **The desktop**: windows, glass, Dock, widgets and wallpaper, drawn by the Pi's GPU at 1920x1080.
- **Applications**: Safari, Chrome, Visual Studio Code, LibreOffice, VLC, Photos, Maps without its maps, Chess in 3D.
- **Films and sound**: HEVC by the Pi's own decoder, other formats by the processor; sound on HDMI or on a Bluetooth speaker.
- **Networks**: Ethernet; Wi-Fi from macOS's own menu, WPA2 and WPA3, joined again by itself after a restart.
- **Bluetooth** from System Settings: a speaker plays, and Apple's Magic Mouse works.
- **Files from elsewhere**: `.dmg` files open by a double click, and FAT32 and exFAT volumes are read and written.
- **The rest of a computer**: USB disks, keyboards and mice, fan, clock, power button, restart and shut down, an encrypted swap.

**Since 27 December a Pi 5 starts by itself from a disk that our installer made**: a USB SSD, no network cable, the desktop in 1 min 45 s at the first start and in
under a minute at the later ones, then Wi-Fi and Safari. The same day brought WPA3, and a fix for every application that died at its first scroll:
[Apple's kernel lets them do what the published one refuses](patches/0251-bsd-osfmk-any-application-may-have-its-work-interval.patch). A second screen lights on the other HDMI port, with no monitor tried on it yet. Applications ran for eight hours and a half in a row
without a crash on 22 December.

| | | |
|---|---|---|
| ![About This Mac on the board, in French: a drawing of a Raspberry Pi 5, Broadcom BCM2712, macOS Golden Gate 27.2.1](docs/assets/screens/2026-12-28-about-this-mac.jpg) | ![The login window of a disk that the installer made](docs/assets/screens/2026-12-28-login-window.jpg) | ![Visual Studio Code](docs/assets/screens/2026-12-26-visual-studio-code.jpg) |
| ![WebGL in Chrome](docs/assets/screens/2026-12-26-webgl.jpg) | ![Pi Companion](docs/assets/screens/2026-12-26-pi-companion.jpg) | ![Chess](docs/assets/screens/2026-12-20-chess.jpg) |

<details>
<summary><b>The whole table, with what is missing and what was never tried</b></summary>

| | On a real Pi 5 (4 GB) |
|---|---|
| Boot to the desktop from a USB SSD | works, by itself: the kernel runs 24 s after the power, the desktop is there at 1 min 45 s at the first start, and 53 s after a restart (27 December, one measure each); by the bench's network the kernel starts 37 s after the power and shows its first picture 13 s later, the desktop answers after some 80 s; the usual start has Apple's security on ([`docs/boot-profiles.md`](docs/boot-profiles.md)) |
| Wallpaper, windows, text, shadows, Dock, glass | works, drawn by the GPU |
| Clock and Control Center in the menu bar, icons of folders, disks and System Settings | works |
| Scrolling | works in System Settings and the Finder, which died at the first live scroll until 27 December |
| Four cores | works |
| USB | a disk, a keyboard and a mouse on our own small stack, in the everyday profile; with `dtvusb=apple` **Apple's own USB stack** drives the board, for whatever macOS has a driver for: the whole desktop ran on it, disk included; hubs and other devices are still to be plugged |
| Speed | an application already in memory opens in 1.1 to 2.5 s, from the disk in 3.5 to 5 s, Safari in 2 and 6 to 10; the GPU fills the screen in 20 to 28 % less time than two days ago; the root disk is read at 299 MB/s; the cores run at 1,500 to 2,400 MHz following the load |
| Memory | swaps to the disk as a Mac does, encrypted: on a 4 GB board 3 GiB are filled in 10.5 s and applications still open beside it; when the swap is full too, the program that asks for too much is ended and the desktop goes on |
| Ethernet | works; a guard of ours refuses Apple's servers, and with `dtvnet_open=0` all but the local network |
| Disk images and foreign volumes | **`.dmg` files open** (since 28 December), compressed ones too; FAT32, exFAT, APFS and HFS+ volumes are written and read back the same. Tried with images and with the start partition; a real USB stick, and the shared folders of Windows, are still to come |
| Restart and Shut Down | restart the board, and turn it off |
| Fan, power button, real-time clock | works; macOS sets the clock from a public time server, not Apple's |
| Wi-Fi | **works from macOS's own menu**: WPA2 in both bands and, since 27 December, **WPA3**, which the chip's own firmware does: joined in 0.6 s. A WPA2 network is joined again by macOS alone after a restart, and was held for 55 minutes, until the shutdown; 10 ms to the router and 3.85 MB/s in 2.4 GHz with our own tool. A network that takes both is joined as WPA2; hidden networks are written, not tried |
| NVMe | the driver is in: macOS writes and reads a disk under QEMU; **no disk tried on the board yet** |
| Two displays | the second port is driven from the pixels to the wires, up to 3840x2160, with its own desktop, sizes and sleep (`dtvscreen2=1`); it ran beside the first for hours **with no monitor plugged in**: a real one is the next trial |
| Chess | works, drawn in 3D by the GPU, about 6 images a second during a game (it draws when its pieces move) |
| Sensors, `diskutil`, speech voices | temperature and fan speed where macOS looks for them; disks are listed and mounted |
| Apple's applications | Photos, Calculator, TextEdit, Freeform, System Settings, Activity Monitor open and draw; Maps draws, without maps; QuickTime Player shows a movie it is given; Preview shows a PNG and a HEIC; OpenGL draws in a window on the GPU: Grapher shows its 3D and 2D documents, the heaviest tried at 4.3 images a second; SceneKit and SpriteKit draw, Music opens; the desktop's widgets and the icons that macOS composes anew are right |
| Other applications | **Visual Studio Code, Google Chrome, LibreOffice, Notepad Next and VLC open and stay**; VLC plays a film with its sound; Chrome draws WebGL at 60 images a second and plays a film of 1080p at 30 images a second with a fifth of the processor; a page full of animations runs there at 30 images a second (Safari: 58) |
| Films | HEVC is decoded by the Pi's own decoder, for every program that plays through VideoToolbox, Safari and QuickTime Player included: 368 images a second in 1920x1080, 85 in 3840x2160, each the same as the software decoder's; of a film at 60 images a second in Safari, 47 to 49 are seen, 39 to 46 while Safari's glass toolbar lies over it; other formats are decoded by the processor |
| The web | every public site opens in Safari, but Apple's, whose servers are refused ([`docs/web-access.md`](docs/web-access.md)); through the bench's relay and, for a first site, by Wi-Fi through a home router; Apple's Sandbox is around it in the usual start. CSS and canvas animate at 58 to 60 images a second; JavaScript's floats and sorting take about 250 ms on our test page, whole-number arithmetic is slow (one instruction the Pi's processor lacks, computed by the kernel); WebGL 1 and 2 draw, at 58 images a second, occlusion queries included; no WebGPU yet |
| Resolutions | 1920x1080, and five smaller sizes down to 1024x768, scaled by the display hardware; the one chosen in a session is kept over a restart (changed by a program; System Settings not tried) |
| A television that crops its edges | macOS's Underscan slider shrinks the desktop, and its value is kept over a restart; the picture is a little soft from a move of the slider to the next restart (tried on a capture dongle, not on a television yet) |
| A Mac's security | **the usual start since 26 December**: Apple's own Sandbox, AMFI, Quarantine, EndpointSecurity and AppleSystemPolicy, with System Integrity Protection on; 56 of the 59 checks of [`tools/bench/secparity`](tools/bench/secparity/README.md) give what a Mac gives; an hour of applications went without a crash. Not there: the sealed system volume, pointer authentication, a Secure Enclave ([what is still missing](docs/security-debt.md)) |
| Metal features | heaps, texture views with a swizzle, and 4x MSAA (offered only to programs named at boot); compute grids of any size, barriers in partial groups included; a long compute job runs in slices, so the desktop keeps moving; groups of more than 256 threads are refused |
| Bluetooth | macOS's own, with its switch in System Settings: **a speaker (B&O Beoplay) was found, paired and connected by a click there, and plays music and films**, and **Apple's Magic Mouse** works; keyboards, headphones and microphones were not tried yet; the chip's firmware is Raspberry Pi OS's, to be given by you |
| Sound | apps play on HDMI, 48 kHz stereo, when the screen says it has sound, and the volume acts (recorded by a capture dongle, not tried on a television yet) |
| A Raspberry Pi 5 with 8 or 16 GB | prepared by reading and by tests on a computer, **never started on one** ([`docs/hardware/pi5-8gb.md`](docs/hardware/pi5-8gb.md)) |
| App Store, Apple ID | not there |

The drivers for the board's devices are recent, each behind a boot argument that is off by default
([`kexts/README.md`](kexts/README.md)), and they have run on one board only. Boots last hours, not days: on 22 December, rounds of six applications, Safari, WebGL and sound ran for 8 h 30 without a crash or a GPU fault. A disk of the Beta ran nine hours in the night of 27 December, at rest, until it was shut down.
The journal of every run is [`HIL_JOURNAL.md`](HIL_JOURNAL.md), failures included.

</details>

## Pi Companion

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/assets/readme/companion-dark.webp">
  <img src="docs/assets/readme/companion-light.webp" alt="Pi Companion, a window with two presets, Fast and Full macOS, and a switch for each group of services: Siri, Suggestions, Photos analysis, Messages and FaceTime, Find My, Wallet. 45 processes fewer, 137 MB of memory back.">
</picture>

A Mac runs some forty services that can do nothing on a Pi: there is no Neural Engine, and no Apple account. darwin-pi5 leaves them at rest, and
[Pi Companion](tools/companion/README.md), a small application in English and French, wakes the ones you want. On our board, measured once three minutes and a half after the start, that
is 45 processes and 137 MB less, and the processor calms down two minutes sooner.

It is also a good example of what a kernel from source is for: with its protection on, macOS refuses to let these services rest, and
[a hundred lines or so of ours](patches/0248-bsd-launchd-is-given-a-longer-list-of-the-services-that-may-rest-macOS-route.patch) make it accept those forty, and no other.

## Which project is for you

Three projects run macOS 27 on a Raspberry Pi 5, without a virtual machine. They read each other's work and share fixes.

- **You want to use macOS on a Pi today:** take [**Pectin**](https://github.com/Cosmo/pectin), which is simple and has good
  defaults, or [**Project Malum**](https://github.com/Cam396/ProjectMalum), which has more to tune. Both have an installer, more
  boards and more devices.
- **You want to read, change or build the kernel, or keep Apple's protections on:** you are in the right place.

| On 28 December 2026 | darwin-pi5 | [Pectin](https://github.com/Cosmo/pectin) | [Project Malum](https://github.com/Cam396/ProjectMalum) |
|---|---|---|---|
| Kernel | **built from Apple's source**, 241 patches | Apple's binary, adapted | Apple's binary, adapted |
| System Integrity Protection | **on** | off ([its setting](https://github.com/Cosmo/pectin/blob/76cb1c7/tools/prepare/26B131.json)) | off ([its page](https://github.com/Cam396/ProjectMalum/blob/9e7ee669/README.md#security)) |
| Installer | [**beta**](https://github.com/elkir0/darwin-pi5/releases/tag/v0.1.0-beta.2), **an application** or the Terminal; started one Pi 5 | **yes**, one command | **yes**, one command, from a Mac or Linux |
| Boards it ran on | one Pi 5, 4 GB | **Pi 5, CM5, Pi 500+** | Pi 5, 8 GB; a CM5 once |
| Starts from | a USB disk | **USB, SD card, NVMe** | SD card, macOS then on it or on an NVMe disk |
| Wi-Fi | **works, WPA2 and WPA3**, from macOS's menu | **works, WPA2 and WPA3, hidden networks** ¹ | **works, WPA2** |
| Bluetooth | **works**: a speaker and a Magic Mouse tried | **works** | starts; mice and headsets to be tested |
| NVMe | driver written, tried in an emulator only | **works, over 500 MB/s** | **works, up to 880 MB/s** |
| Displays | one, 1080p at 60 Hz; a second lights, no monitor tried | **two, up to 4K** and 144 Hz | two, partly; up to 120 Hz |
| Films in HEVC | **decoded by the Pi's chip** | **decoded by the Pi's chip** | by the processor |
| Shown running | VS Code, Chrome, LibreOffice, VLC, Safari | Safari, Metal apps, camera, GPIO | **Xcode, the iPhone Simulator**, Firefox, Spotify, Minecraft |

<sub>From each project's own pages at [Pectin `76cb1c7`](https://github.com/Cosmo/pectin/blob/76cb1c7/README.md) and [Malum `9e7ee669`](https://github.com/Cam396/ProjectMalum/blob/9e7ee669/docs/STATUS.md); nothing was
measured side by side. ¹ Shown on an earlier build, says Pectin. A mistake, or news? [Open an
issue](https://github.com/elkir0/darwin-pi5/issues/new), we will mend the table.</sub>

**We owe them a lot.** The logic of our Ethernet, Wi-Fi, NVMe, HEVC, Bluetooth, fan and power button drivers comes from Project
Malum, by [Cam396](https://github.com/Cam396), and from Pectin, by [Cosmo](https://github.com/Cosmo). What we find that helps them goes back as pull requests.

## How it fits together

```text
Raspberry Pi 5 firmware
  └─ TF-A armstub (EL3 → EL2)
      └─ bootloader/        our loader: device tree, boot arguments, hands over to XNU at EL1
          └─ XNU            xnu-12377.121.6 + patches/, with Apple's kexts and ours (kexts/) prelinked
              ├─ APFS root on a USB SSD: your macOS 27.2.1
              └─ WindowServer
                  └─ Metal plug-in (tools/gpu/metal)
                      └─ Apple's AIR shaders → Mesa NIR (tools/gpu/air) → v3d → the Pi's GPU
```

| Path | What |
|---|---|
| [`patches/`](patches/) | the kernel: the series on Apple's XNU |
| [`bootloader/`](bootloader/) | the bare-metal loader |
| [`kexts/`](kexts/) | our drivers: display, HEVC decoder, USB disk and input, Ethernet, Wi-Fi, Bluetooth, NVMe, fan, power button, sensors |
| [`tools/companion/`](tools/companion/) | Pi Companion, the application of the Pi |
| [`tools/window/`](tools/window/), [`tools/installer/`](tools/installer/) | darwin-pi5 Installer: its window, and its engine, which is the command line too |
| [`tools/gpu/`](tools/gpu/) | Metal plug-in, AIR to NIR compiler, Mesa patches, a dry run of the GPU on a Mac |
| [`tools/`](tools/) | device tree, prelinker, PAC rewriter, root image, trust cache |
| [`docs/`](docs/) | facts with their sources, open questions, decisions, research notes |
| [`hil_tools/`](hil_tools/) | the bench: power, serial console, HDMI captures |
| [`tests/`](tests/) | more than 4,600 tests that run without a board |

## Try it

**[Beta 02](https://github.com/elkir0/darwin-pi5/releases/tag/v0.1.0-beta.2) is the version to download.** On an Apple silicon Mac, **darwin-pi5 Installer** takes Apple's restore image from Apple, joins it with our kernel and drivers, and
writes a USB SSD; the Pi 5 then starts from it by itself. Choose the drive, the account, the language and the options in its window
([the guide, step by step](docs/install.md)); there is a command line for who prefers it.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/assets/readme/installer-dark.webp">
  <img src="docs/assets/readme/installer-light.webp" alt="darwin-pi5 Installer: at the left the choice of the drive, at the right the installation, nine stages with one bar over them">
</picture>

It erases the drive that you give it, and has run on one Pi 5 with 4 GB: whatever your board does,
[tell us](https://github.com/elkir0/darwin-pi5/issues/new). A version for Windows and Linux is being studied.

To build it yourself, the kernel and the loader build from a clean checkout, on an Apple silicon Mac with Xcode:

```sh
./scripts/bootstrap.sh && source .venv/bin/activate
make check                  # lint, tests, documentation
make loader BOARD=pi5

./scripts/fetch-xnu.sh      # Apple's source, from Apple's GitHub
./scripts/apply-patches.sh
```

[`docs/building-xnu.md`](docs/building-xnu.md) has the kernel build, and
[`configs/macos-27/lab/README.md`](configs/macos-27/lab/README.md) how the lab's own disk is made by hand.

**Help is welcome**, most of all from who has another board, an NVMe disk, a Bluetooth keyboard or headphones:
[`CONTRIBUTING.md`](CONTRIBUTING.md), and [the next tasks](NEXT_TASK.md).

## Questions

<details>
<summary><b>Is it a virtual machine, or an emulator?</b></summary>

Neither. The board starts our loader, then our kernel, then Apple's `launchd`, on the Pi's own four cores.
</details>

<details>
<summary><b>Is it fast?</b></summary>

As a desktop, it is comfortable: applications open in 1 to 10 seconds, WebGL runs at about 60 images a second. Pages that
count a lot in JavaScript are slow, for want of one instruction in the Pi's processor.
</details>

<details>
<summary><b>What does "a kernel built from source" change for me?</b></summary>

If you only want to use macOS on a Pi, not much: take one of [the two others](#which-project-is-for-you). If you want to know why something
fails, or to change it, everything: the line is there, and the build takes a couple of minutes.
</details>

<details>
<summary><b>Is it legal?</b></summary>

Apple's licence allows macOS on Apple's computers only. This is research. The repository holds no file of Apple's: you bring your own copy of
macOS, and what you do with it is your choice.
</details>

<details>
<summary><b>Can I sign in with my Apple Account, or use the App Store?</b></summary>

No. The board has no Secure Enclave, and our network guard refuses Apple's servers on purpose.
</details>

<details>
<summary><b>Does it run on a Pi 4, a Pi 500, a Compute Module 5?</b></summary>

Not on a Pi 4. The Pi 500 and the CM5 have the same chip and were never tried; Pectin supports them. A Pi 5 with 8 or 16 GB
[is prepared](docs/hardware/pi5-8gb.md), and nobody has started one yet: yours could be the first.
</details>

## Thanks

[Project Malum](https://github.com/Cam396/ProjectMalum) and [Pectin](https://github.com/Cosmo/pectin), first ([above](#which-project-is-for-you)). And:

- [HakiOS](https://github.com/oosexgang/hakios-xnu-kernel): the AIR to NIR compiler and the Metal plug-in started there.
- [ios-sweet](https://github.com/dipa-studio/ios-sweet), [UniXNU](https://github.com/UniXNU/UniXNU) and
  [onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos), which runs macOS on an XNU built from source
  on a tablet: kernel patches ported from each.
- [xnu-on-pi](https://github.com/tansanrao/xnu-on-pi) had an XNU built from source on the Pi 4 and the Pi 5 first, with a
  userland of its own.
- [DarwinTV](https://github.com/Vincas94/darwintv), the tvOS port this repository comes from, and
  [Mesa](https://www.mesa3d.org/), whose `v3d` driver does the drawing.

What was taken from whom, patch by patch: [`patches/README.md`](patches/README.md) and
[`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md).

## How it was made

Most of the code and of the notes were written with AI assistants, directed and tested on real hardware by the author.
Each hardware claim has a source and a confidence in [`docs/facts.md`](docs/facts.md). Treat what is not there as
provisional. The history before this publication is not included; some research notes are in French.

## Licence

Several licences apply, and [`REUSE.toml`](REUSE.toml) says which covers each file:

- the original code and documentation: **MIT** ([`LICENSE`](LICENSE));
- the kernel patches, and the Metal plug-in imported from HakiOS: **APSL-2.0** ([`LICENSE.APSL`](LICENSE.APSL));
- the AIR compiler and the Mesa patches: **MIT**.

No Apple firmware, kernel binary, framework or disk image is in this repository. You bring your own macOS.
The captures show macOS's interface, which is Apple's. darwin-pi5 is not affiliated with or endorsed by Apple or
Raspberry Pi. Nothing here is meant to bypass activation or DRM.
