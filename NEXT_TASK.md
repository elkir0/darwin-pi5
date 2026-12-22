# Next tasks

As of 2026-12-21, night, in this order ([`ROADMAP.md`](ROADMAP.md) has the reasons):

1. **Hours of sound**: applications play on HDMI by DMA and the volume acts; an endurance with sound, then a real television.
2. **The display modes by hand**: six sizes work, changed by a program; the list in System Settings, then HiDPI modes ([the note](docs/research/2026-12-21-hdmi-modes.md)).
3. **The cost of a frame**: the kernel waits for each GPU job, which holds translucent CSS boxes at about 6 images a second and Grapher's heaviest document at about one; WindowServer's frame also pays a 9 ms copy, which a flip of the HVS would remove (one flip proved).
4. **GPU handles kept for the window server**: one program that takes them all brings it down; today only our Metal plug-in limits a program, the kernel should.
5. **The first second of Safari**: the first specialization of each pipeline still makes an animation wait.
6. **QuickTime Player without a movie** shows no window (given one, it shows it).
7. **Join a real Wi-Fi network**, and use a real NVMe disk.

The questions are in [`docs/open-questions.md`](docs/open-questions.md), the state in [`STATUS.md`](STATUS.md).
