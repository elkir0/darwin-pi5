# jscvt-probe

FJCVTZS on this core against the kernel's C reference (osfmk/arm64/dtv_jscvt.h's algorithm, copied
in), then the cost of 200,000 of them. On the Pi 5 every FJCVTZS traps into the kernel (patch 0187,
or the EL0 vector itself with dtvjscvt_fast=1, patch 0199); on a Mac it is native.
Build and run: `clang -arch arm64e -mmacosx-version-min=13.0 -O2 -o jscvt_probe jscvt_probe.c && ./jscvt_probe` -- it prints `jscvt-probe: N of N right` and `jscvt-probe: NNN ns each`.
