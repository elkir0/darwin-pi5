# Next tasks

As of 2026-12-23, afternoon, in this order ([`ROADMAP.md`](ROADMAP.md) has the reasons):

1. **The strict profile as the one for the web** (Apple's six security modules, SIP on): WebGL is drawn by the GPU there now. Compare it with the `daily` profile over an hour of use, then decide whether `daily` takes it. Until then the web goes through a relay and its list ([`docs/web-access.md`](docs/web-access.md)), with no account and no password.
2. **The GPU**: of a film at 60 images a second, 47 to 49 are seen, and the desktop is composed 54 to 57 times: a frame of the window server is 5 to 6 GPU jobs of about 3 ms. Fewer jobs a frame, or the surface shown without a copy. Grapher's 4,096 compute jobs a frame, grouped in fewer.
3. **Small faults seen**: the round buttons of an inactive window drawn as thin arcs at times; `locationd` crashes once in about one boot in three and is started again, probably a race of its own that slower cores meet more often (not confirmed).
4. **The boot line is nearly full**: the `daily` profile takes 1,021 of the 1,023 bytes the kernel reads. The settled arguments have to become defaults.
5. **The Underscan slider**: a second display, and a television unplugged and plugged in again, are not tried. A value moved less than about 5 s before a restart can be lost.
6. **The recovery of a USB disk command** that gets no answer (patch 0209) has not been seen at work on the board.
7. **What the neighbours do and we do not yet** ([the note](docs/research/2026-12-22-pectin-and-malum.md)): the end of a frame by interrupt, several NVMe commands at once, compute groups of 1,024 threads (256 here).
8. **A real television** for the sound and the slider, HiDPI modes, and the list of System Settings by hand.
9. **Join a real Wi-Fi network**, and use a real NVMe disk.

The questions are in [`docs/open-questions.md`](docs/open-questions.md), the state in [`STATUS.md`](STATUS.md).
