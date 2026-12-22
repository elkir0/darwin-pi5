# tools/gpu/air — AIR to NIR frontend and `libdtv-air` dispatcher

<!-- REUSE-IgnoreStart (the licence lines quoted below are other files') -->

This directory holds the AIR (Apple Intermediate Representation) to Mesa NIR
frontend, the `air_metal.c` / `air_metal.h` Gallium compiler/dispatcher library
(`libdtv-air.dylib`), and its standalone test harness (`air_metal_test.c`).

## Provenance and licence

Imported from [`oosexgang/hakios-xnu-kernel`](https://github.com/oosexgang/hakios-xnu-kernel)
at commit `e72c3ed`, directory `components/metal/tools/mesa/air/`.
All imported source files retain their original `Copyright © 2026 HakiOS
contributors` and `SPDX-License-Identifier: MIT` notices.

`scripts/build-mesa.sh` copies these files into `third_party/mesa/src/compiler/air/`
after applying `tools/gpu/mesa-patches/*.patch` and builds:

- `build/gpu/libdtv-air.dylib` (tvOS arm64, install name
  `/usr/local/lib/libdtv-air.dylib`, Gallium `v3d` + `softpipe`, linked with
  `tools/gpu/dtvdrm`)
- `build/gpu/host/libdtv-air.dylib` and `build/gpu/host/air_metal_test`
  (macOS host, Gallium `softpipe` only, no `v3d` or `dtvdrm`)
- `build/gpu/macos-guest/libdtv-air.dylib` and `build/gpu/macos-guest/air_metal_test`
  (macOS 13.0 arm64 guest, Gallium `softpipe` only, install name
  `/usr/local/lib/libdtv-air.dylib`)
- `build/gpu/macos-guest-v3d/libdtv-air.dylib` and `build/gpu/macos-guest-v3d/dtv-v3d-clear`
  (`--macos-guest-v3d`: the same macOS 13.0 arm64e guest target and install name, Gallium
  `v3d` + `softpipe`, linked with `tools/gpu/dtvdrm`, as the tvOS build is)

`scripts/build-mesa.sh --macos-guest` builds the guest's copy: the same softpipe library and test
harness as the host, for a `-mmacosx-version-min=13.0` arm64 target, in its own build directory
(`build/mesa-macos-guest/`), ad hoc signed.
Meson gives a native build the install name `@rpath/libdtv-air.dylib`, so the script sets the name
the guest's `DtvMetal.bundle` `dlopen`s with `install_name_tool -id` after the link; the deployment
target is `-mmacosx-version-min=13.0`, with `-arch arm64`, in every compile and link argument list
of the meson native file.
It is laid into the macOS root at `/usr/local/lib/libdtv-air.dylib`, and the deployment target
matters: the host build (`minos 27.0`) is refused by macOS 13.5's dyld.

## Changes made from upstream `e72c3ed`

Only two imported files were modified; all other 15 files in this directory are
unchanged from `e72c3ed`.

### `air_metal.c`

1. **Unconditional headers outside `#ifdef GALLIUM_FREEDRENO`**: Moved
   `frontend/winsys_handle.h`, `drm-uapi/drm_fourcc.h`, `util/driconf.h`,
   `util/simple_mtx.h`, `util/blob.h`, `util/mesa-blake3.h`, `nir_serialize.h`,
   `util/xmlconfig.h`, `<errno.h>`, `<sys/resource.h>`, `<time.h>`, and (on
   `__APPLE__`) `<malloc/malloc.h>` / `<sys/sysctl.h>` out of the
   `GALLIUM_FREEDRENO` guard. HakiOS always compiled with freedreno enabled; on
   DarwinTV, host builds use softpipe only and tvOS builds use v3d + softpipe.
2. **Boot-arg name**: Renamed the software-rasteriser boot argument checked by
   `boot_asks_for_software()` from `rwa_software=` to `dtvmetal_software=` (while
   keeping the `RWA_SOFTWARE=1` environment variable unchanged).
3. **`GALLIUM_V3D` screen creation**: Replaced the `GALLIUM_FREEDRENO` block in
   `rwa_device_open()` with a `GALLIUM_V3D` block that opens DarwinTV's
   `DtvV3D` IOKit shim via `dtvdrm_open()`, initializes `v3d/driinfo_v3d.h`
   options via `driParseOptionInfo()`, and creates the Gallium screen via
   `v3d_drm_screen_create(fd, &config)` (matching `tools/gpu/clear/dtv_v3d_clear.c`),
   with explicit failure messages if `dtvdrm_open()` or `v3d_drm_screen_create()`
   fails. Stored `drm_fd` and the `driOptionCache` structs on `struct rwa_device`
   so `rwa_device_close()` and `rwa_device_open()` error cleanup release them
   cleanly. When either fails, the device falls back to softpipe and logs the
   failure once through Mesa's log (`libdtv-air: warning: falling back to softpipe:
   ...`) instead of refusing, so a boot with no GPU that does not pass
   `dtvmetal_software=1` still draws; a build without `v3d` still refuses.
4. **Guard freedreno/ir3 cost functions**: Guarded `pack_lone_varyings()` and
   the ir3-backed implementations of `rwa_ir3_cost()` and `rwa_ir3_pair_cost()`
   behind `#ifdef GALLIUM_FREEDRENO` (keeping `cost_now_ms()` unconditional for
   `rwa_render_create()`). When `GALLIUM_FREEDRENO` is not defined, stub
   implementations remain exported under the `rwa_*` ABI and return `-1` with
   `"this build has no freedreno/ir3 compiler"`.

### `air_to_nir.c`

1. **Mesa 27 `nir_parameter_mode` enum**: Changed `.mode = nir_var_function_temp`
   to `.mode = nir_parameter_out` in `translate_callee()` (two sites for return
   out-parameters). In Mesa 27.0.0-devel, `nir_parameter.mode` is
   `enum nir_parameter_mode` (`nir_parameter_in` / `nir_parameter_out` /
   `nir_parameter_inout`) rather than `nir_variable_mode`; passing
   `nir_var_function_temp` truncated `524288` to `0` (`nir_parameter_in`).
2. **Mesa 27 removal of `nir_split_var_copies`**: Removed the call
   `NIR_PASS(_, c.nir, nir_split_var_copies);` in `air_to_nir()`. Upstream Mesa
   27 removed `nir_split_var_copies` because `nir_lower_var_copies` (already
   called on the next line) lowers aggregate deref copies directly.

### Format 550 (DarwinTV, 2026-12-08)

`air_metal.c` serves Apple's private pixel formats 550 and 551 as `RGBA16Float`. QuartzCore of
tvOS 16.6 gives them to its intermediate targets on any machine whose MobileGestalt `ChipID` is not
`0xfe00` (where it takes `RGBA16Float` itself); HakiOS's table refused them, and `backboardd`
aborted on "Metal failed to build render pipeline" (`logs/qemu_20261208-g2b-i-notile.log`).

### V3D stand-in textures and sampler (DarwinTV, 2026-12-18)

On the V3D screen `bind_stage()` puts a real texture of the shader's kind and a real sampler at every unit
a stage's tex instructions reach (`struct rwa_tex_uses`, read off the NIR when the pipeline is made) and
the draw leaves empty: RGBA8 Unorm/Sint/Uint by the type the shader reads; 1x1 transparent for 1D, 2D
(`null_view` itself) and cube, 2x2 for multisample, and for 3D a 2x2x2 table whose corners are their own
coordinates (the identity under linear filtering); the sampler is linear, without mips, normalized and
clamped to the edge. One line per pipeline, stage and unit through Mesa's log
(`... binds a stand-in ... at unit N: nothing was bound there`), at most 64 a device. v3d writes the
texture state of an empty unit as GPU address 0, and with Mesa patch 0011 a sample takes the view at its
texture index and the sampler at its sampler index. Reimplemented after ProjectMalum's `dummy_tex()` and
`dflt_sampler()` (<https://github.com/cam396/ProjectMalum>, `malum-metal/rwa/malum_gpud.c`, commit
`28a56f8`; Copyright (c) 2026 cam396, MIT). Softpipe keeps `null_view`, `null_sampler` and its sampler
pairing.

### The vertex number on the V3D (DarwinTV, 2026-12-19)

Mesa's v3d loads a vertex stage's vertex and instance numbers only when the shader's info names them
(`system_values_read`), and nothing on this path runs `nir_shader_gather_info`: `declare_system_values()` names them at
the end of `finalize_for_gallium()`, on every screen. And on the V3D a supplied stage that fetches no attribute is given
a vertex state of no elements, instead of the generated quad's: v3dx_draw.c then emits the dummy attribute that the
hardware needs read by the coordinate and the vertex shader both (GFXH-930, GFXH-1602). Without these,
CoreAnimation's `fixed_vert_lph_gen` pulled its corners from a random index. After ProjectMalum's `f2e64b4` and
`ffacb84` (`malum-metal/rwa/patches/0005`, `0006`; Copyright (c) 2026 cam396, MIT).

### Halves and integers (DarwinTV, 2026-12-19)

`widen_16bit()` (softpipe and the V3D) turns a half into the float32 of the same number and a short into the 32-bit
integer, so it has to know which of the two each 16-bit value is, and NIR does not say. `w16_kinds()` decides it for
whole groups: the values joined by copies, vectors, selects and phis are one kind, from what makes them, else from what
reads them, and where an operation makes or reads a member as the other kind a conversion goes between. Before, the type
NIR gives to a copy or a vector (uint, which only means "bits") was taken at its word, and a half that went through one
reached its reader as its raw bits. `tests/test_air_half.py`.

### Numbers that are not 32 bits wide (DarwinTV, 2026-12-20)

Found by running Project Malum's AIR test shaders (`tests/graphics/air-unit`, MIT) through this directory, then
about 180 small kernels of our own on softpipe and on the board:

- **64-bit integers** (`lower_int64`): V3D has none, nobody lowered them, and Mesa's compiler calls `abort()` on the
  first. They are lowered as Mesa's Vulkan driver does it. `RWA_LOWER_INT64=1` makes softpipe run the same code,
  which is how its arithmetic is tested without a board.
- **8- and 16-bit values** (`widen_16bit`): a value the pass had replaced lost its width, so a negative `short` or
  `char` out of a buffer was a large positive number, and two halves packed in a word were wrong. A store of one kept
  the widened value: on the V3D a `half4` was written as 16 bytes, over what follows it.
- **Saturating, halving and other operations** (`air_intrinsics.c`): written out where NIR's own operation stops at 32
  bits or is missing from a driver.
- **Constant tables** indexed at run time: `load_constant` aborts on V3D too. They are the uniforms of GL's default block
  there (`constant_data_to_uniforms_instr`).
- **Threadgroup buffers**: V3D's compiler has to be told that their size comes with the dispatch
  (`has_variable_shared_mem`). It used address 0 as their base.
- **A buffer whose metadata names no address space** (AIR of metallib 2.4): its pointer type says it.

Not taken: a threadgroup pointer made into an integer and back, refused with a sentence.
`tests/test_air_int64.py`, `test_air_narrow.py`, `test_air_v3d_code.py`, `test_air_address_space.py`,
`test_air_malum.py`.

### Per-configuration variant compilation of a fragment stage with a run-time `config_buffer` (DarwinTV, 2026-12-19)

CoreAnimation draws with a GENERIC fragment shader while a configuration's own pipeline is being made: one
function with every feature on, and a 52-byte constant buffer, `config_buffer` at `[[buffer(0)]]`, says at run time
which are used. On the Pi 5's V3D it is 45,000 instructions with 363 register spills -- 19 s to compile, twice a
boot, with the window server waiting. The configuration is known at each draw, on the processor, so instead of
compiling the generic shader, `air_metal.c` compiles a VARIANT of it for each configuration: a copy of its NIR
whose loads from `config_buffer` are replaced by the bytes bound at the draw, so that every branch and loop folds
away. A specialised pipeline of the same function compiles in 0.1 to 0.3 s.

The stage is detected at pipeline creation (`config_stage_keep`, where `make_stage_cso` would compile the
fragment stage): a `constant` buffer named `config_buffer`, used, not a member of an argument buffer, of 1 to 64
bytes (`RWA_CONFIG_MAX_SIZE`); every `load_ubo` of its index with a constant index and a constant offset inside
that size; and more than 4,000 NIR instructions (`RWA_CONFIG_MIN_INSTRUCTIONS` -- below that the generic compile
is already fast enough that keeping a copy of the NIR costs more than it saves). The translated NIR is kept in the
pipeline's own ralloc context and nothing is compiled yet.

At the draw (`config_variant_for`, before `bind_fs_state`), the configuration's bytes are read from the buffer
bound at the config's index (`b->map` plus the draw's offset, the way `bind_stage` finds both through
`direct_buffer_offset`), and a variant with the same bytes is looked for, through a hash of them; one is made when
there is none, optimised by the passes the frontend runs after it folds function constants, plus loop unrolling, and
compiled by `make_stage_cso`, whose cache then shares equal variants between pipelines. Each variant keeps what
depends on the compiled stage: on softpipe `make_stage_cso` fills the sampler pairing (`sw_pair`), which differs from
one variant to the next.

A variant is made in one of two ways.

- **By partial evaluation** (`air_specialize.c`): the kept NIR is walked as the configuration makes it run. What the
  configuration decides is computed, only the side of a branch that is taken is followed, a loop is copied once for
  each iteration, and only the few hundred instructions reached are copied. The passes then have a small shader to
  optimise. On an M4, over 400 configurations, a variant costs 0.09 ms before the backend (median; 0.96 ms at worst)
  where the other way costs 5.9 ms (7.1).
- **The slow way**, as every variant was made at first: the whole kept NIR (25,631 instructions) is cloned, the loads
  replaced by immediates, and the passes find what is dead. It is what remains when the first refuses: a loop that
  stops on something the configuration does not decide or has more iterations than the driver unrolls, an instruction
  or a jump of a kind it does not copy, and a constant that is not a number. NIR's passes may answer a clamped NaN in
  two ways; CoreAnimation's shader has one for the numbers it has no case for. A refusal is said once a pipeline in
  Mesa's log and counted in the line `dtvmetal_varlog=1` gives.

At most 512 variants a pipeline (`RWA_CONFIG_MAX_VARIANTS`); past that the least recently used is released
(`release_stage_cso`). A variant takes about 125 KB of memory on the V3D, nearly all of it the NIR the driver keeps, so
a pipeline whose 512 are all in use holds about 60 MB. When the buffer is not mapped, or a variant cannot be made, the
whole generic shader is compiled and used, as before, and said once in Mesa's log; a draw that works today never fails.

On by default, on every screen. The switches, each read once:

| Boot argument | Environment (the Mac) | What it does |
| --- | --- | --- |
| `dtvmetal_inline=0` | `RWA_INLINE_CONFIG=0` | no variants: the whole generic shader, as CoreAnimation wrote it |
| `dtvmetal_varslow=1` | `RWA_VARIANT_SLOW=1` | every variant made the slow way, to compare the two |
| `dtvmetal_varcache=1` | `RWA_VARIANT_CACHE=1` | finished variants kept in the disk cache for a later process |
| `dtvmetal_varlog=1` | `RWA_VARIANT_LOG=1` | a log line for every variant, with its configuration and times |
| | `RWA_VARIANT_CHECK=1` | each variant made both ways, and whether the two are the same program |

Without `dtvmetal_varlog=1`, Mesa's log has one line for each of the first 64 variants of a process: the function, the
variant's number, the milliseconds, the NIR instructions before and after. With it there is no limit, and the line goes
on with the configuration's bytes in hex, the instructions walked and copied (or why the slow way was taken), and the
time of each part: evaluate (or clone and fold), optimise, backend. The V3D compiles at the first draw that has the
variant, so the line is written after that draw.

Tests: `tests/test_generic_config.py`, `tests/test_air_variant_specialize.py` (both ways on CoreAnimation's own shader,
the same pixels for 400 configurations), `tests/test_air_variant_table.py`, `tests/test_air_variant_cache.py`.

<!-- REUSE-IgnoreEnd -->
