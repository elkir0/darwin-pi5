# Next tasks

As of 2026-12-24, in this order ([`ROADMAP.md`](ROADMAP.md) has the reasons):

1. **Pair Bluetooth devices**: macOS's Bluetooth is on and finds devices (`dtvbt=1`); a keyboard, a mouse, a gamepad and a headset are to be paired by hand.
2. **Apple's own USB stack** (`dtvusb=apple`, off by default): the whole desktop ran on it, root disk included (`m27-hw-251`, [the note](docs/hardware/usb-apple-stack.md)). Plug a hub, other disks, a sound card, a serial adapter; then decide whether the everyday profile takes it: applications open as fast as with our own small stack.
3. **Start a Pi from a disk made by the installer** ([the factory](docs/installer-factory.md)), then publish a kit: the notices of Mesa in it and a build without the builder's paths come first.
4. **A Raspberry Pi 5 of 8 or 16 GB**: everything we could read is mended, nothing was started on one ([the list for the first start](docs/hardware/pi5-8gb.md)).
5. **The strict profile as the one for the web**: compare it with the `daily` profile over an hour of use, then decide whether `daily` takes it. The web is open since 24 December, but to Apple's servers ([`docs/web-access.md`](docs/web-access.md)): on the `daily` profile there is no Sandbox around it.
6. **The GPU**: of a film at 60 images a second, 47 to 49 are seen, and the desktop is composed 54 to 57 times: a frame of the window server is 5 to 6 GPU jobs of about 3 ms. Fewer jobs a frame, or the surface shown without a copy. Grapher's 4,096 compute jobs a frame, grouped in fewer.
7. **Small faults seen**: the round buttons of an inactive window drawn as thin arcs at times; `locationd` crashes once in about one boot in three and is started again, probably a race of its own that slower cores meet more often (not confirmed).
8. **What the neighbours do and we do not yet** ([the note](docs/research/2026-12-22-pectin-and-malum.md)): the end of a frame by interrupt, several NVMe commands at once, compute groups of 1,024 threads (256 here).
9. **A real television** for the sound and the Underscan slider, HiDPI modes, and the list of System Settings by hand.
10. **Join a real Wi-Fi network**, and use a real NVMe disk.

The questions are in [`docs/open-questions.md`](docs/open-questions.md), the state in [`STATUS.md`](STATUS.md).
