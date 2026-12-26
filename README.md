<div align="center">
  <img src="assets/logo.svg" alt="darwin-pi5 logo" width="110">
  <h1>darwin-pi5</h1>
  <p><strong>The macOS 27.2.1 desktop on a Raspberry Pi 5, on an XNU kernel built from source.</strong></p>
  <p>
    <img alt="status" src="https://img.shields.io/badge/status-research%2C%20pre--alpha-orange">
    <img alt="license" src="https://img.shields.io/badge/license-MIT%20%2B%20APSL--2.0-blue">
    <img alt="platform" src="https://img.shields.io/badge/platform-Raspberry%20Pi%205-c51a4a">
    <img alt="XNU" src="https://img.shields.io/badge/XNU-xnu--12377.121.6-lightgrey">
  </p>
</div>

![Visual Studio Code in front of Chrome, Safari and LibreOffice on the macOS 27.2.1 desktop of a Raspberry Pi 5, with System Integrity Protection on](docs/assets/screens/2026-12-26-visual-studio-code.jpg)

This is an HDMI capture of a Raspberry Pi 5. The kernel under it is not Apple's binary: it is Apple's published XNU
source, with the patches of this repository, compiled with Xcode. The userland is macOS 27.2.1 (26B131), from your own
copy. The GPU draws Apple's own CoreAnimation shaders, compiled for the Pi through Mesa. In this picture System Integrity
Protection is on, and Apple's own Sandbox and code signing checks are at work.

To our knowledge, it is the first macOS desktop on a Raspberry Pi 5 over a kernel built from source.
If you know of an earlier one, open an issue and this sentence will change.

> [!WARNING]
> Research code, run on one board. It is incomplete, some of macOS's protections are still lifted
> ([the list](docs/security-debt.md)), and it gets no security updates. Use a board that holds nothing you care about, and no
> Apple account or password of yours. **There is no installer to download yet** ([below](#try-it)).

## The kernel

Apple has not published macOS 27's kernel source. The newest tag is `xnu-12377.121.6`, the macOS 26 generation.
This repository makes that kernel run macOS 27's userland on a board Apple never supported:

- **230 patches**, one change each, applied with `git am` to Apple's tag. No fork, no binary: [`patches/`](patches/),
  explained in [`docs/patches.md`](docs/patches.md).
- **A board configuration for the BCM2712**: GIC-400, the architectural timer, PL011, PCIe and the RP1, USB (xHCI), SD card,
  four cores by PSCI.
- **No pointer authentication on the Cortex-A76**: Apple's PAC instructions are rewritten as pages come in, after their
  signature has been checked ([ADR 0023](docs/decisions/0023-whole-system-on-apfs-apple-security-pac-after-validation.md)).
- **Apple's own kexts on top**, linked against our kernel by a prelinker of ours ([`tools/prelink/`](tools/prelink/)).
- **A driver for the V3D 7.1 GPU**, in the kernel, for Mesa, and one for the chip's HEVC decoder, in our display kext.

Because it is source, you can read it, change it, add a `printf` and rebuild it in a couple of minutes on a Mac.

What that gave in one night, on 25 December:

- the machine stopped for good once 2 GiB were in use; **macOS now swaps as on a Mac**, to encrypted files (patches 0242, 0245);
- Notepad Next died for want of System V semaphores: a line of the kernel's configuration (0245);
- programs that bring their own libraries were refused: what the kernel answers `dyld` is now what a Mac answers (0244).

And **Apple's six security modules run on it with System Integrity Protection on**, since the kernel can be made to give them
what they expect.

## Where it stands (26 December 2026)

| | On a real Pi 5 (4 GB) |
|---|---|
| Boot to the desktop from a USB SSD | works; by the bench's network the kernel starts 37 s after the power and shows its first picture 13 s later, the desktop answers after some 80 s; the usual start has Apple's security on ([`docs/boot-profiles.md`](docs/boot-profiles.md)) |
| Wallpaper, windows, text, shadows, Dock, glass | works, drawn by the GPU |
| Clock and Control Center in the menu bar, icons of folders and disks | works |
| Four cores | works |
| USB | a disk, a keyboard and a mouse on our own small stack, in the everyday profile; with `dtvusb=apple` **Apple's own USB stack** drives the board, for whatever macOS has a driver for: the whole desktop ran on it, disk included; hubs and other devices are still to be plugged |
| Speed | an application already in memory opens in 1.1 to 2.5 s, from the disk in 3.5 to 5 s, Safari in 2 and 6 to 10; the GPU fills the screen in 20 to 28 % less time than two days ago; the root disk is read at 299 MB/s; the cores run at 1,500 to 2,400 MHz following the load |
| Memory | swaps to the disk as a Mac does, encrypted: on a 4 GB board 3 GiB are filled in 10.5 s and applications still open beside it; when the swap is full too, the program that asks for too much is ended and the desktop goes on |
| Ethernet | works; a guard of ours refuses Apple's servers, and with `dtvnet_open=0` all but the local network |
| Restart and Shut Down | restart the board, and turn it off |
| Fan, power button, real-time clock | works; macOS sets the clock from a public time server, not Apple's (tried against a server of the bench) |
| Wi-Fi | the driver is in: it hears the networks of both bands on the board, and joins a WPA2 network in our tests, against a fake card; **no real access point tried yet**, and macOS's Wi-Fi menu does not drive it |
| NVMe | the driver is in: macOS writes and reads a disk under QEMU; **no disk tried on the board yet** |
| Two displays | one for now; a second is not written |
| Chess | works, drawn in 3D by the GPU, about 6 images a second during a game (it draws when its pieces move) |
| Sensors, `diskutil`, speech voices | temperature and fan speed where macOS looks for them; disks are listed and mounted |
| Apple's applications | Photos, Calculator, TextEdit, Freeform, System Settings, Activity Monitor open and draw; Maps draws, without maps; QuickTime Player shows a movie it is given; Preview shows a PNG and a HEIC; OpenGL draws in a window on the GPU: Grapher shows its 3D and 2D documents, the heaviest tried at 4.3 images a second; SceneKit and SpriteKit draw, Music opens; the desktop's widgets and the icons that macOS composes anew are right |
| Other applications | **Visual Studio Code, Google Chrome, VLC, LibreOffice and Notepad Next open and stay**; Chrome draws WebGL at 60 images a second and plays a film of 1080p at 30 images a second with a fifth of the processor; a page full of animations runs there at 30 images a second (Safari: 58) |
| Films | HEVC is decoded by the Pi's own decoder, for every program that plays through VideoToolbox, Safari and QuickTime Player included: 368 images a second in 1920x1080, 85 in 3840x2160, each the same as the software decoder's; of a film at 60 images a second in Safari, 47 to 49 are seen, 39 to 46 while Safari's glass toolbar lies over it; other formats are decoded by the processor |
| The web | every public site opens in Safari, but Apple's, whose servers are refused ([`docs/web-access.md`](docs/web-access.md)); tried through the bench's relay, not on a home router yet; Apple's Sandbox is around it in the usual start. CSS and canvas animate at 58 to 60 images a second; JavaScript's floats and sorting take about 250 ms on our test page, whole-number arithmetic is slow (one instruction the Pi's processor lacks, computed by the kernel); WebGL 1 and 2 draw, at 58 images a second, occlusion queries included; no WebGPU yet |
| Resolutions | 1920x1080, and five smaller sizes down to 1024x768, scaled by the display hardware; the one chosen in a session is kept over a restart (changed by a program; System Settings not tried) |
| A television that crops its edges | macOS's Underscan slider shrinks the desktop, and its value is kept over a restart; the picture is a little soft from a move of the slider to the next restart (tried on a capture dongle, not on a television yet) |
| A Mac's security | **the usual start since 26 December**: Apple's own Sandbox, AMFI, Quarantine, EndpointSecurity and AppleSystemPolicy, with System Integrity Protection on; 56 of the 59 checks of [`tools/bench/secparity`](tools/bench/secparity/README.md) give what a Mac gives; an hour of applications went without a crash. Not there: the sealed system volume, pointer authentication, a Secure Enclave ([what is still missing](docs/security-debt.md)) |
| Metal features | heaps, texture views with a swizzle, and 4x MSAA (offered only to programs named at boot); compute grids of any size, barriers in partial groups included; a long compute job runs in slices, so the desktop keeps moving; groups of more than 256 threads are refused |
| Bluetooth | macOS's own is on, with its switch in System Settings, and finds devices; **none was paired yet**; the chip's firmware is Raspberry Pi OS's, to be given by you |
| Sound | apps play on HDMI, 48 kHz stereo, when the screen says it has sound, and the volume acts (recorded by a capture dongle, not tried on a television yet) |
| A Raspberry Pi 5 with 8 or 16 GB | prepared by reading and by tests on a computer, **never started on one** ([`docs/hardware/pi5-8gb.md`](docs/hardware/pi5-8gb.md)) |
| App Store, Apple ID | not there |

The drivers for the board's devices are recent, each behind a boot argument that is off by default
([`kexts/README.md`](kexts/README.md)), and they have run on one board only. Boots last hours, not days: on 22 December, rounds of six applications, Safari, WebGL and sound ran for 8 h 30 without a crash or a GPU fault.
The journal of every run is [`HIL_JOURNAL.md`](HIL_JOURNAL.md), failures included.

The captures below are of 21 December (six applications) and 20 December (Safari, Chess), with the kernel, the loader and the GPU
library of this repository; the one at the top is of 26 December.

| | | |
|---|---|---|
| ![Safari](docs/assets/screens/2026-12-20-safari.jpg) | ![Chess](docs/assets/screens/2026-12-20-chess.jpg) | ![Six applications](docs/assets/screens/2026-12-21-six-applications.jpg) |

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
| [`tools/gpu/`](tools/gpu/) | Metal plug-in, AIR to NIR compiler, Mesa patches, a dry run of the GPU on a Mac |
| [`tools/`](tools/) | device tree, prelinker, PAC rewriter, root image, trust cache |
| [`docs/`](docs/) | facts with their sources, open questions, decisions, research notes |
| [`hil_tools/`](hil_tools/) | the bench: power, serial console, HDMI captures |
| [`tests/`](tests/) | more than 4,200 tests that run without a board |

## Try it

You need an Apple silicon Mac with Xcode. The kernel and the loader build from a clean checkout:

```sh
./scripts/bootstrap.sh && source .venv/bin/activate
make check                  # lint, tests, documentation
make loader BOARD=pi5

./scripts/fetch-xnu.sh      # Apple's source, from Apple's GitHub
./scripts/apply-patches.sh
```

[`docs/building-xnu.md`](docs/building-xnu.md) has the kernel build.
**There is no image to download, and no installer to download yet.** The repository can make an installer kit
(`make installer`, [the factory](docs/installer-factory.md)): from your own restore image and on your own Mac, it makes a disk
meant to start a Pi 5 alone ([the guide](docs/install.md)). Such a disk passes Apple's file system checks and reaches the login
window under QEMU; none has started a Pi yet, so no kit is published. The lab's own disk is made by hand, by the notes of
[`configs/macos-27/lab/README.md`](configs/macos-27/lab/README.md).

## Other projects, and what this one owes them

- [Project Malum](https://github.com/Cam396/ProjectMalum) and [Pectin](https://github.com/Cosmo/pectin) run the same macOS on the
  same board by the other road: they adapt Apple's own kernel binary. They have proved more on real
  boards (joining a Wi-Fi network, NVMe disks, Xcode), they drive two displays, and they have an installer. Our Wi-Fi and
  NVMe drivers are written and wait for that proof (the table above); a second display is not written yet. **If you want to install macOS on a Pi 5 today, go there.**
  Come here for a kernel that you can read, change and build. Several fixes here and the device logic of our Ethernet, Wi-Fi,
  NVMe, HEVC, Bluetooth, fan and power button drivers come from them; what we find that helps them goes back as pull requests.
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
