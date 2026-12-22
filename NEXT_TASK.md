# Next tasks

As of 2026-12-22, morning, in this order ([`ROADMAP.md`](ROADMAP.md) has the reasons):

1. **Stability**: an endurance of eight hours of applications, Safari, WebGL and sound on the `daily` profile is running; read it to its end, and find why the count of processes still rises slowly.
2. **The security of a real Mac**: Apple's Sandbox and AMFI's checks, around WebKit's processes first, then for the whole system ([`docs/security-debt.md`](docs/security-debt.md)). Until then the web goes through a relay and its list ([`docs/web-access.md`](docs/web-access.md)), with no account and no password.
3. **The GPU**: `dtvgpu_quick=` (patch 0210) wakes only the programs that are served; it is built and tested on the Mac, not run on the board yet. Then Grapher's 4,096 compute jobs a frame, grouped in fewer.
4. **Icons composed anew** come out as noise: the images the icon service computes hold NaN; the ones in the icon cache are right.
5. **The recovery of a USB disk command** that gets no answer (patch 0209) has not been seen at work on the board.
6. **A real television** for the sound, HiDPI modes, the list of System Settings by hand, and QuickTime Player without a movie.
7. **Join a real Wi-Fi network**, and use a real NVMe disk.

The questions are in [`docs/open-questions.md`](docs/open-questions.md), the state in [`STATUS.md`](STATUS.md).
