# Next tasks

As of 2026-12-19, in this order:

1. **Reproduce the desktop** of the current image in a second boot, and hold it for ten minutes.
2. **Speed.** About 250 GPU jobs are sent for one image: close to one a draw, each loading and storing the whole screen.
   Keep one job for the draws of one framebuffer, then measure with `dtvmetal_stats` (`tools/gpu/metal/README.md`).
3. **The mouse.** Bind every HID interface of a composite USB device, not only the first (patch 0171).
4. **What is missing on screen:** the clock and Control Center (Q182), the disk icon's image (Q180), the bright colours of
   some icons.

The questions are in [`docs/open-questions.md`](docs/open-questions.md), the state in [`STATUS.md`](STATUS.md).
