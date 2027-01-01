<p align="center">
  <img src="docs/assets/readme/hero.webp" width="100%" alt="A Raspberry Pi 5 opens like a car's hood: the board at the bottom, a page of kernel source code above it, the macOS desktop on top. macOS, with the hood open.">
</p>

<p align="center">
  <strong>The real macOS 27 desktop on a Raspberry Pi 5, over a kernel you can read, change and rebuild.</strong><br>
  No virtual machine. No Linux underneath. System Integrity Protection on. 4 GB is enough.
</p>

<p align="center">
  <a href="https://github.com/elkir0/darwin-pi5/releases/tag/v0.1.0-beta.7"><strong>Download the beta</strong></a> ·
  <a href="#change-macos-in-an-afternoon">Change the kernel</a> ·
  <a href="#come-and-build-it-with-us"><strong>Join in</strong></a> ·
  <a href="docs/what-works.md">What works</a> ·
  <a href="docs/">Docs</a>
</p>

<p align="center">
  <img src="docs/assets/demo.webp" width="860" alt="The macOS 27.2.1 desktop of a Raspberry Pi 5: a Terminal that says Raspberry Pi 5 Model B and System Integrity Protection enabled, then Visual Studio Code, WebGL in Chrome, films in Safari and VLC, Pi Companion, and Chess"><br>
  <sub>Recorded from the HDMI port of a 4 GB Pi 5. The waits are cut; the 3D scene and the film run at their own speed.</sub>
</p>

## It found a bug in macOS

A program on our Pi kept freezing, even once our kernel followed Apple's own rule. With a closed kernel you would shrug. With this one we opened
the file and read why: the kernel can call a thread to help, then send it away with nothing to do. Nobody comes back.

Then we looked at real Macs. **The same fault is in Apple's own kernel.** On a Mac with an M4 and macOS 27.0.1, a program of less than 90 lines that uses
only Apple's public functions loses up to 7 of its 9 groups of queues in one minute. **[Try it on yours](docs/articles/a-pi-found-a-bug-in-macos.md).**

| An older test, run again and again | Frozen for ever |
|---|---|
| A Mac with an M1, macOS 27.4 beta | 6 runs of 40 |
| A Pi 5 with Project Malum, before our fix | 10 of 100 |
| The same Pi, with our fix | **0 of 100** |

<sub>Measured by the author of Project Malum, who [merged it](https://github.com/Cam396/ProjectMalum/pull/96) the same day.</sub>

That is what an open hood is for.

## Change macOS in an afternoon

| 1. Edit | 2. Build | 3. Start |
|---|---|---|
| Apple's published XNU, and [249 small patches](patches/), one idea in each | **92 seconds** on an M4 Mac | the desktop is back **about 50 seconds** after a restart |

```sh
./scripts/bootstrap.sh && source .venv/bin/activate
./scripts/fetch-xnu.sh        # Apple's source, from Apple's GitHub
./scripts/apply-patches.sh    # ours, on top
```

Then [build it](docs/building-xnu.md). Add a `printf` and the kernel says it on the serial port. No board yet? More than 4,600 tests run without one.

## Come and build it with us

This was built by one person with AI assistants and one Raspberry Pi. It has gone as far as one desk can go. **We are looking for people who would like
to make a part of it theirs**, and a first-time contributor is as welcome as a kernel veteran.

| You have… | You could… |
|---|---|
| **ten minutes** | [read one patch and tell us what is not clear](https://github.com/elkir0/darwin-pi5/issues/15) |
| **another language** | [translate Pi Companion](https://github.com/elkir0/darwin-pi5/issues/16) |
| **a Pi 5 with 8 or 16 GB** | [be the first to start it](https://github.com/elkir0/darwin-pi5/issues/11) |
| **an NVMe drive** | [try the driver that no real disk has met](https://github.com/elkir0/darwin-pi5/issues/12) |
| **a taste for assembly** | [make JavaScript's whole numbers fast](https://github.com/elkir0/darwin-pi5/issues/14): one missing instruction, a big win |
| **GPU or Mesa knowledge** | help Apple's shaders run on the Pi: [compiler and Metal driver](tools/gpu/) |
| **a Windows PC, or Linux** | make a disk without a Mac: [new, and nobody has done it with a real drive yet](docs/install.md#on-a-windows-pc) |

Not sure where you fit? [Say hello](https://github.com/elkir0/darwin-pi5/discussions). Code written with AI is fine here, as long as you can explain it:
[how we work](CONTRIBUTING.md).

## See it

| | |
|---|---|
| ![WebGL in Chrome](docs/assets/screens/2026-12-26-webgl.jpg) **60 images a second**, on the Pi's own GPU | ![About This Mac, with a drawing of a Raspberry Pi 5](docs/assets/screens/2026-12-28-about-this-mac.jpg) **About This Mac** knows where it is |
| ![Visual Studio Code](docs/assets/screens/2026-12-26-visual-studio-code.jpg) **Visual Studio Code** | ![Chess](docs/assets/screens/2026-12-20-chess.jpg) **Chess**, in Metal |

**Works:** Safari, Chrome, VLC, LibreOffice · HEVC films decoded by the Pi's chip · Wi-Fi with WPA2 and WPA3 · a Bluetooth speaker and a Magic Mouse ·
sound · USB drives · `.dmg` files.

**Does not:** App Store and Apple Account · security updates · an SD card for macOS · a Pi 4. JavaScript that counts a lot is slow. **Never tried:** NVMe, 8 and
16 GB, a second monitor. [The whole list, line by line](docs/what-works.md)

## Install it

You need an Apple silicon Mac or, new and less tried, [a Windows PC](docs/install.md#on-a-windows-pc) or [Linux](docs/install.md#on-linux-or-on-windows), with 100 GB free, a Pi 5 and a USB SSD of 64 GB or more. **The SSD is erased.**

1. [Download **darwin-pi5 Installer**](https://github.com/elkir0/darwin-pi5/releases/tag/v0.1.0-beta.7) and open it.
2. Choose the drive, your account and your language. It takes macOS from Apple (25.6 GB).
3. Move the SSD to the Pi and plug in the power.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/assets/readme/installer-dark.webp">
  <img src="docs/assets/readme/installer-light.webp" alt="darwin-pi5 Installer: the choice of the drive, then the installation, nine stages with one bar over them">
</picture>

[The guide, step by step](docs/install.md)

> [!WARNING]
> A beta, run on one board. It gets no security updates and [some protections are still missing](docs/security-debt.md): use a Pi that
> holds nothing you care about, and no Apple Account or password of yours.

## Is this the one for you?

Three projects run macOS 27 on a Pi 5, and they help each other. [**Pectin**](https://github.com/Cosmo/pectin) keeps it simple.
[**Project Malum**](https://github.com/Cam396/ProjectMalum) runs the most, Xcode included. Both adapt the kernel that Apple ships, and run on more boards.
**Come here to see how it works, to change it, or to keep Apple's protection on.** [Side by side](docs/compare.md)

<details>
<summary><b>How it fits together, and where the code is</b></summary>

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
</details>

<details>
<summary><b>Is it a virtual machine, or an emulator?</b></summary>

Neither. The board starts our loader, then our kernel, then Apple's `launchd`, on the Pi's own four cores.
</details>

<details>
<summary><b>Is it legal?</b></summary>

Apple's licence allows macOS on Apple's computers only. This is research. The repository holds no file of Apple's: you bring your own copy of
macOS, and what you do with it is your choice.
</details>

## Thanks

[Project Malum](https://github.com/Cam396/ProjectMalum) and [Pectin](https://github.com/Cosmo/pectin), first ([compared](docs/compare.md)). And:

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
