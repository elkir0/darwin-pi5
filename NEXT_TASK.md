# Next tasks

As of 2026-12-22, afternoon, in this order ([`ROADMAP.md`](ROADMAP.md) has the reasons):

1. **WebGL in Apple's Sandbox**: under the strict profile (Apple's six security modules, SIP on) Safari opens and WebKit runs in its sandbox, but its GPU process may not load our Metal plug-in ([Q188](docs/open-questions.md)). Until the strict profile is the one for daily use, the web goes through a relay and its list ([`docs/web-access.md`](docs/web-access.md)), with no account and no password.
2. **The first login under the strict profile**: the account directory answers nobody for 25 to 45 seconds; find which programs take the processors then.
3. **The GPU**: Grapher's 4,096 compute jobs a frame, grouped in fewer; decide whether `dtvgpu_quick=3` (21 % more compute jobs a second in one document) goes in the `daily` profile.
4. **Icons composed anew** come out as noise: the images the icon service computes hold NaN; the ones in the icon cache are right.
5. **The recovery of a USB disk command** that gets no answer (patch 0209) has not been seen at work on the board.
6. **A real television** for the sound, HiDPI modes, the list of System Settings by hand, and QuickTime Player without a movie.
7. **Join a real Wi-Fi network**, and use a real NVMe disk.

The questions are in [`docs/open-questions.md`](docs/open-questions.md), the state in [`STATUS.md`](STATUS.md).
