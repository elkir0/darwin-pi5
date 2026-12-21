# Next tasks

As of 2026-12-21, night, in this order ([`ROADMAP.md`](ROADMAP.md) has the reasons):

1. **The cost of a frame**: Chess's frame takes 43 ms on the submission thread for 28 ms of GPU work, because the kernel waits for each job; WindowServer's frame also pays a 9 ms copy, and drawing in place instead costs the GPU more.
2. **Preview's pictures**: Core Image fails to make a kernel from a string on our GPU device, and the picture stays white without one.
3. **WebGL**: the context is lost at creation even with WebKit's GPU process on our device; ANGLE's setup is to be traced.
4. **QuickTime Player without a movie** shows no window (given one, it shows it; the Open panel itself works).
5. **Whole-number JavaScript** (FJCVTZS emulated, 30 million times in one test) and **each frame by a flip of the HVS** (one flip proved).
6. **Join a real Wi-Fi network**, and use a real NVMe disk on the board.

The questions are in [`docs/open-questions.md`](docs/open-questions.md), the state in [`STATUS.md`](STATUS.md).
