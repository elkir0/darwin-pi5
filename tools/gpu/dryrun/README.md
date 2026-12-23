# tools/gpu/dryrun: the Pi 5's V3D with no GPU

<!-- SPDX-License-Identifier: MIT -->

`v3d-dryrun` makes one draw with two functions of a `.metallib`, on a Mac, through what the Pi 5
runs: `libdtv-air` (`tools/gpu/air`), Mesa's v3d driver and `dtvdrm` (`tools/gpu/dtvdrm`).
Under them, `fake_kernel.c` stands in for `DtvV3D`.
It says it is the board's V3D 7.1, gives each BO memory and an address, and checks each job: its
command lists and tile memory lie in BOs, and every BO it names exists.

**What it cannot see.** No shader is run and no pixel is drawn.
It shows what Mesa compiled and what the GPU would be told, not whether the picture is right.
A fault of the MMU, the caches, the timing or our kernel driver is still seen only on the board.

## A queue of jobs

`DTV_FAKE_QUEUE` gives the fake kernel the board's queue of jobs (`dtvgpu_queue=1`): with `1` a job
ends a little later on another thread (`DTV_FAKE_SEED` chooses the delays), with `2` only when
somebody waits for it. Until then the memory of its BOs is out of the processor's reach, and the
program stops with a line that names the BO touched too early (`DTV_FAKE_READS=1`: only for a
write, since the kernel is not told which BOs a job only reads). `tests/test_v3d_queue.py` drives
`libdtv-air` that way.

## What a job writes in a surface

`DTV_FAKE_DAMAGE=1` makes the fake kernel one that wants to know which part of an imported surface
a job writes, as `DtvV3D` does with the boot argument `dtvfbdamage` (`struct dtv_v3d_damage_ext` of
`tools/gpu/dtvdrm/dtv_v3d_abi.h`): it refuses a job whose extension is not right, and
`rwa_dryrun_surface_written()` tells what was said. Without it a job with that extension is
refused, as by a kernel that has never heard of it. `tests/test_v3d_damage.py` uses both.

## Build and use

```sh
bash scripts/build-mesa.sh --host-v3d     # into build/gpu/host-v3d/
NIR_DEBUG=novalidate V3D_DEBUG=cl build/gpu/host-v3d/v3d-dryrun \
    FILE.metallib VERTEX FRAGMENT \
    [--constants-vertex "0=1 3=0"] [--constants-fragment "..."] [--format N[,M]] [--draws N] \
    [--vary-config | --configs FILE] [--sample-target INDEX]
```

It draws a strip of 4 vertices, with a buffer, a texture and a sampler bound wherever one is
wanted, and writes no file of its own.
`--format N,M` gives the pipeline a second target, of format M.
A constant is a whole number, `0=1`, or its bytes in hexadecimal, `0=x0403`, as the Metal plug-in's
`fcvals` lines have them.
`--draws N` draws N times into the same target and waits once, as the Metal plug-in does for a
command buffer; it prints how many jobs that made, each a load and a store of the whole target.
`--sample-target INDEX` binds that target as the fragment function's texture INDEX: each draw then
ends the job before it, since what it reads must be in memory.
`--configs FILE` makes one draw for each line of FILE, up to 64 bytes in hex, which the fragment
stage's buffer 0 holds for that draw: the configurations a line of `dtvmetal_varlog=1` gives
(`tools/gpu/air/README.md`) can be made again here.
It exits 0 when the draw reached the fake kernel and passed its checks; otherwise 1, with a
sentence on stderr.
A stage that fetches `[[attribute(n)]]`s or takes an argument buffer is refused.
`tests/test_v3d_dryrun.py` reads what it prints.

The last line of a successful run is `cache N hits M misses`, the disk cache's totals for the
process (`rwa_shader_cache_stats`). The cache is off unless `RWA_SHADER_CACHE=1` (or
`dtvmetal_cache=1` in the boot args on the guest) and then lives in `RWA_SHADER_CACHE_DIR` when
that is set, else in the per-user `com.darwintv.gpu` directory; off, the line reads
`cache 0 hits 0 misses` and no directory is made. `V3D_DEBUG=cache` prints nothing in this
build (`mesa_logd` is compiled out without `MESA_DEBUG`), which is why the bench prints the
counters itself. A run closes the device before exiting, which waits for the cache's store
queue, so what one run wrote the next one can hit.

`NIR_DEBUG=novalidate` is needed for now: Mesa's assertions are on in this build, and its NIR
validation stops at `widen_16bit` (`tools/gpu/air/air_metal.c`), which leaves a `half4` output its
16-bit type while what is stored is 32-bit.

`V3D_DEBUG` takes a list of words, separated by commas, and prints on stderr:

- `cl`: the command lists, the shader record and the attributes of the draw, decoded
- `shaderdb`: one line for each shader: instructions, threads, uniforms, spills
- `vs`, `fs`: the vertex (and coordinate) or the fragment shader, from NIR to QPU code
- `qpu`: the QPU code of every shader
