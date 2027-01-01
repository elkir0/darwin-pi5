# Three ways to run macOS on a Pi 5

Three projects run macOS 27 on a Raspberry Pi 5, without a virtual machine. They read each other's work and share fixes.

- **You want to use macOS on a Pi today:** take [**Pectin**](https://github.com/Cosmo/pectin), which is simple and has good
  defaults, or [**Project Malum**](https://github.com/Cam396/ProjectMalum), which has more to tune. Both have an installer, more
  boards and more devices.
- **You want to read, change or build the kernel, or keep Apple's protections on:** you are in the right place.

| On 28 December 2026 | darwin-pi5 | [Pectin](https://github.com/Cosmo/pectin) | [Project Malum](https://github.com/Cam396/ProjectMalum) |
|---|---|---|---|
| Kernel | **built from Apple's source**, 249 patches | Apple's binary, adapted | Apple's binary, adapted |
| System Integrity Protection | **on** | off ([its setting](https://github.com/Cosmo/pectin/blob/76cb1c7/tools/prepare/26B131.json)) | off ([its page](https://github.com/Cam396/ProjectMalum/blob/9e7ee669/README.md#security)) |
| Installer | [**beta**](https://github.com/elkir0/darwin-pi5/releases/tag/v0.1.0-beta.7), **an application** for the Mac and, since Beta 07, for Windows; or the Terminal, on Linux too; a disk made on a Mac started one Pi 5, those of Windows and Linux an emulator | **yes**, one command | **yes**, one command, from a Mac or Linux |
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
