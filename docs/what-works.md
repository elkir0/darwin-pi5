# What works, and what was never tried

Everything here was seen on a real Raspberry Pi 5 with 4 GB, unless the line says otherwise.

| | On a real Pi 5 (4 GB) |
|---|---|
| Boot to the desktop from a USB SSD | works, by itself: the kernel runs 24 s after the power, the desktop is there at 1 min 45 s at the first start, and 53 s after a restart (27 December, one measure each); by the bench's network the kernel starts 37 s after the power and shows its first picture 13 s later, the desktop answers after some 80 s; the usual start has Apple's security on ([`docs/boot-profiles.md`](boot-profiles.md)) |
| Wallpaper, windows, text, shadows, Dock, glass | works, drawn by the GPU |
| Clock and Control Center in the menu bar, icons of folders, disks and System Settings | works |
| Scrolling | works in System Settings and the Finder, which died at the first live scroll until 27 December |
| Four cores | works |
| USB | a disk, a keyboard and a mouse on our own small stack; with `dtvusb=apple` **Apple's own USB stack** drives the board, for whatever macOS has a driver for: the whole desktop ran on it, disk included; hubs and other devices are still to be plugged |
| Speed | an application already in memory opens in 1.1 to 2.5 s, from the disk in 3.5 to 5 s, Safari in 2 and 6 to 10; the GPU fills the screen in 20 to 28 % less time than two days ago; the root disk is read at 299 MB/s; the cores run at 1,500 to 2,400 MHz following the load |
| Memory | swaps to the disk as a Mac does, encrypted: on a 4 GB board 3 GiB are filled in 10.5 s and applications still open beside it; when the swap is full too, the program that asks for too much is ended and the desktop goes on |
| Ethernet | works; a guard of ours refuses Apple's servers, and with `dtvnet_open=0` all but the local network |
| Disk images and foreign volumes | **`.dmg` files open** (since 28 December), compressed ones too; FAT32, exFAT, APFS and HFS+ volumes are written and read back the same. Tried with images and with the start partition; a real USB stick, and the shared folders of Windows, are still to come |
| Restart and Shut Down | restart the board, and turn it off; since 29 December a kernel that stops is started again by itself, and since 30 December macOS writes its crash report at the next start, as on a Mac ([where](install.md#after-a-crash)) |
| Settings kept in NVRAM | Lockdown Mode and what the `nvram` command sets are there after a restart, since 30 December; a power cut in the middle of a save leaves the settings of the save before (five cuts of five) |
| Making the disk | on a Mac by an application; on Linux from the Terminal, tried on Debian 13 in a virtual machine and in an emulator, not with a real drive; Windows never tried ([the guide](install.md)) |
| Fan, power button, real-time clock | works; macOS sets the clock from a public time server, not Apple's |
| Wi-Fi | **works from macOS's own menu**: WPA2 in both bands and, since 27 December, **WPA3**, which the chip's own firmware does: joined in 0.6 s. A WPA2 network is joined again by macOS alone after a restart, and was held for 55 minutes, until the shutdown; 10 ms to the router and 3.85 MB/s in 2.4 GHz with our own tool; since 29 December, in 5 GHz, 10.4 MB/s received and 9.9 sent. A network that takes both is joined as WPA2; hidden networks are written, not tried |
| NVMe | the driver is in: macOS writes and reads a disk under QEMU; **no disk tried on the board yet** |
| Two displays | the second port is driven from the pixels to the wires, up to 3840x2160, with its own desktop, sizes and sleep (`dtvscreen2=1`); it ran beside the first for hours **with no monitor plugged in**: a real one is the next trial |
| Chess | works, drawn in 3D by the GPU, about 6 images a second during a game (it draws when its pieces move) |
| Sensors, `diskutil`, speech voices | temperature and fan speed where macOS looks for them; disks are listed and mounted |
| Apple's applications | Photos, Calculator, TextEdit, Freeform, System Settings, Activity Monitor open and draw; Maps draws, without maps; QuickTime Player shows a movie it is given; Preview shows a PNG and a HEIC; OpenGL draws in a window on the GPU: Grapher shows its 3D and 2D documents, the heaviest tried at 4.3 images a second; SceneKit and SpriteKit draw, Music opens; the desktop's widgets and the icons that macOS composes anew are right |
| Other applications | **Visual Studio Code, Google Chrome, LibreOffice, Notepad Next and VLC open and stay**; VLC plays a film with its sound; Chrome draws WebGL at 60 images a second and plays a film of 1080p at 30 images a second with a fifth of the processor; a page full of animations runs there at 30 images a second (Safari: 58) |
| Films | HEVC is decoded by the Pi's own decoder, for every program that plays through VideoToolbox, Safari and QuickTime Player included: 368 images a second in 1920x1080, 85 in 3840x2160, each the same as the software decoder's; of a film at 60 images a second in Safari, 47 to 49 are seen, 39 to 46 while Safari's glass toolbar lies over it; other formats are decoded by the processor |
| The web | every public site opens in Safari, but Apple's, whose servers are refused ([`docs/web-access.md`](web-access.md)); through the bench's relay and, for a first site, by Wi-Fi through a home router; Apple's Sandbox is around it in the usual start. CSS and canvas animate at 58 to 60 images a second; JavaScript's floats and sorting take about 250 ms on our test page, whole-number arithmetic is slow (one instruction the Pi's processor lacks, computed by the kernel); WebGL 1 and 2 draw, at 58 images a second, occlusion queries included; no WebGPU yet |
| Resolutions | 1920x1080, and five smaller sizes down to 1024x768, scaled by the display hardware; the one chosen in a session is kept over a restart (changed by a program; System Settings not tried) |
| A television that crops its edges | macOS's Underscan slider shrinks the desktop, and its value is kept over a restart; the picture is a little soft from a move of the slider to the next restart (tried on a capture dongle, not on a television yet) |
| A Mac's security | **the usual start since 26 December**: Apple's own Sandbox, AMFI, Quarantine, EndpointSecurity and AppleSystemPolicy, with System Integrity Protection on; 56 of the 59 checks of [`tools/bench/secparity`](https://github.com/elkir0/darwin-pi5/blob/main/tools/bench/secparity/README.md) give what a Mac gives; an hour of applications went without a crash. Not there: the sealed system volume, pointer authentication, a Secure Enclave ([what is still missing](security-debt.md)) |
| Metal features | heaps, texture views with a swizzle, and 4x MSAA (offered only to programs named at boot); compute grids of any size, barriers in partial groups included; a long compute job runs in slices, so the desktop keeps moving; groups of more than 256 threads are refused |
| Bluetooth | macOS's own, with its switch in System Settings: **a speaker (B&O Beoplay) was found, paired and connected by a click there, and plays music and films**, and **Apple's Magic Mouse** works; keyboards, headphones and microphones were not tried yet; the chip's firmware is Raspberry Pi OS's, to be given by you |
| Sound | apps play on HDMI, 48 kHz stereo, when the screen says it has sound, and the volume acts (recorded by a capture dongle, not tried on a television yet) |
| A Raspberry Pi 5 with 8 or 16 GB | prepared by reading and by tests on a computer, **never started on one** ([`docs/hardware/pi5-8gb.md`](hardware/pi5-8gb.md)) |
| App Store, Apple ID | not there |

The drivers for the board's devices are recent, each behind a boot argument that is off by default
([`kexts/README.md`](https://github.com/elkir0/darwin-pi5/blob/main/kexts/README.md)), and they have run on one board only. Boots last hours, not days: on 22 December, rounds of six applications, Safari, WebGL and sound ran for 8 h 30 without a crash or a GPU fault. A disk of the Beta ran nine hours in the night of 27 December, at rest, until it was shut down.
The journal of every run is [`HIL_JOURNAL.md`](https://github.com/elkir0/darwin-pi5/blob/main/HIL_JOURNAL.md), failures included.
