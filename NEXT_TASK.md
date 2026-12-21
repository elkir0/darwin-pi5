# Next tasks

As of 2026-12-20, night, in this order ([`ROADMAP.md`](ROADMAP.md) has the reasons):

1. **The GPU's clock**: the V3D runs at 500 MHz, its minimum; the firmware allows 1,150. Raising it is the author's decision.
2. **Whole-number JavaScript**: one instruction (FJCVTZS) is emulated at each conversion, 30 million times in one test.
3. **Each frame by a flip of the HVS**: one flip is proved; the frames still go through a 9 ms copy.
4. **WebGL, and OpenGL in Grapher**: shaders compiled from source at run time, not traced yet.
5. **Preview and QuickTime Player**, which fail in small ways.
6. **Join a real Wi-Fi network**, and use a real NVMe disk on the board.

The questions are in [`docs/open-questions.md`](docs/open-questions.md), the state in [`STATUS.md`](STATUS.md).
