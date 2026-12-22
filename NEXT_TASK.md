# Next tasks

As of 2026-12-21, evening, in this order ([`ROADMAP.md`](ROADMAP.md) has the reasons):

1. **The audio DMA's request line**: applications play on HDMI, but a kernel thread feeds the audio FIFO, because the DMA stops after 64 frames, waiting for a request that never comes; the burst length, the thresholds and the clock gate are ruled out. Then a volume that acts, and hours of sound.
2. **The display modes**: macOS sees one mode; announce those of the monitor's EDID, now read, and scale them with the HVS ([the note](docs/research/2026-12-21-hdmi-modes.md)).
3. **The first seconds of Safari**: CoreAnimation's shader variants are made again at each launch, and a CSS animation runs at about one image a second meanwhile; a cache of them (`dtvmetal_varcache=1`, off) finds only half.
4. **The cost of a frame**: the kernel waits for each GPU job, and WindowServer's frame also pays a 9 ms copy; a flip of the HVS would remove it (one flip proved).
5. **QuickTime Player without a movie** shows no window (given one, it shows it).
6. **Join a real Wi-Fi network**, use a real NVMe disk, and hear the sound on a real television.

The questions are in [`docs/open-questions.md`](docs/open-questions.md), the state in [`STATUS.md`](STATUS.md).
