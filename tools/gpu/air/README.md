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

A half that is only moved, from a private array to a texture, has the store alone to say what it is: `air.write_texture`
of halves is now a store of `float16`, and the pass reads that type for the value (an `image_store`'s fourth source).
Before, its bits were stored as a number, about 0 (`tests/test_metal_pixel_transfer.py`).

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

### What Apple's GPU answers, where exp2, log2 and the low bits did (2026-12-28)

Project Malum measured five of Apple's GPU's answers and mended its own translator (`430923f9`, `69c31eeb`, `8011f6c6`,
`851e1f4f`, `54ae145d`; Copyright (c) 2026 cam396, MIT); ours had the same faults. The values were read off an Apple M4
(macOS 27.2) with a program outside this tree: `tests/test_air_values.py` and `tests/test_air_border.py` hold them.

- **pow** (`air_pow`): `pow` and `fast_pow` were `nir_fpow`, exp2(log2(x) * y), which is NaN for every x < 0 and for
  pow(0, 0); Apple answers pow(-2, 2) = 4, pow(-2, 3) = -8, pow(x, 0) = 1 and pow(1, NaN) = 1, in safe math as in fast.
  Now the power of |x| with the sign of x put back for an odd whole exponent, which for a -0 is what tells -inf from
  +inf. A constant exponent that is not whole, a gamma curve, is left as it was and costs what it did; `powr` stays
  `nir_fpow`. (Softpipe computes pow with C's powf, so the fault was the V3D's; the tests hold the new lowering to
  Apple's values all the same.)
- **A float made a char, uchar, short or ushort** (`air_narrow_float`, `narrow_float`): NIR's conversions are 32 bits wide
  and the low bits were kept, so char(128.0) was -128. Held to the type's range in floating point first now, 0 for a NaN.
- **The sRGB pack and unpack** (`air.pack.unorm4x8.srgb.*`, `air.unpack.unorm4x8.srgb.*`): taken for the linear ones,
  silently. Red, green and blue go through the curve, alpha stays linear. They are the four sRGB names of Apple's
  `metal_pack`; a pack or unpack name with any other third part is refused.
- **A shader's own border colour** (`rwa_sampler_state.border_color`): Apple's compiler writes `clamp_to_border` with
  opaque black or white as the address mode of clamp_to_zero and the colour in bits 56-57, and the colour was looked for
  at clamp_to_border's own code, so such a sampler read transparent black. A clamp_to_zero with a colour is
  clamp_to_border now, and the API's descriptor carries its colour too.
- **Safe math**: in `-fno-fast-math` Metal's compiler puts no fast-math flag on anything, and every `air.*` call was
  lowered as if it had them: mix(x, y, 0) was x, min and clamp lost their NaNs. A call without flags keeps NaNs,
  infinities and signed zeros now. The plain arithmetic needed it too: built "exact" it still folded x * 0 and x - x to 0,
  which NIR's rules for them need only nsz and nnan for. And `lp_split_ffma` gives the split multiply and add the fused
  one's restrictions, or fma(x, 0, y) was y. `mix` without flags is x + (y - x) * a, as Metal defines it.

### OpenGL's `texture2D()` on the V3D (DarwinTV, 2026-12-26)

Apple's converter of GLSL programs (`tools/gpu/metal/glcoreir.m`) has each `texture2D()` add to its LOD bias a float of
the uniform buffer, at the offset -1: in front of the buffer (macOS 27, whether the GL state has a bias or not). The
second texture unit's is 48 bytes further, at 47, and is read as it is there, off its place, as on a Mac.
Metal leaves such a read undefined; it is 0 here, no bias, on the V3D as on softpipe (`zero_before_ubo_instr`).
Before that, V3D's compiler was given a float off its place, split it for ever and died: VLC did each time a film
started. `tools/gpu/mesa-patches/0032` mends the splitting for any float whose known offset is no multiple of 4.
Tests: `tests/test_air_alignment.py`.

### Arguments numbered by function constants (DarwinTV, 2026-12-26)

`[[texture(n)]]` may be an expression of function constants: the metadata then names a global that a constructor
computes, not a number. `argument_index()` works it out for buffers, textures, samplers and tables, and refuses by name
what it cannot. It was 0 for all of them when the driver specialises functions itself (`dtvmetal_fc=1`): VideoToolbox's
pixel transfer (`VTMTSComputeFunction`) read and wrote texture 0, the first plane of its source, and left its target
empty. With this, on a Mac, the same transfer through this driver over softpipe gives Apple's bytes.
Tests: `tests/test_metal_pixel_transfer.py`.

### Private arrays and small loops of a kernel (DarwinTV, 2026-12-26)

Private memory is the V3D's memory, so an array that stays there is paid at every access. `unroll_private_loops()`
unrolls a kernel's loops of at most 16 turns whose count is fixed, a loop of two ended by a flag among them
(`count_first_turns`), and keeps the result only if no private memory is left. VideoToolbox's transfer of a film's
picture went from 2,917 instructions of the V3D with 909 accesses to private memory to 791 with none; it had taken 95 ms
a picture on the board. `AIR_KEEP_LOOPS=1` on the Mac leaves the loops. Tests: `tests/test_air_private_loops.py`.

### What a function takes (DarwinTV, 2026-12-22)

`air_reflect.c` reads the metadata of an entry point: each argument's name, index, size and type,
down to the members of its structs, and the `[[stage_in]]` attributes the function reads. It is
what a pipeline's reflection is made of (`rwa_module_reflect`, `tools/gpu/metal/DtvMetalReflection.m`).
The metadata comes from an application, so the reader has bounds on the nesting, the fields and the
names, and `tests/test_air_reflect.py` runs it with the sanitizers over modules cut short, changed
and shuffled. Three differences from Apple's reflection: an argument that is read only under a false
function constant is still called used; a struct that points at itself says so without the struct,
where Apple's leads back to it; and every vertex buffer that a patch's control points read is called
used, where Apple's says so of the first attribute's alone.

### Small draws narrowed to where they land (DarwinTV, 2026-12-23)

The V3D renders by tiles, and a job loads and stores every tile inside the scissors of its draws. The window server
draws small quads into the screen with no scissor: 1920x1080 texels loaded and stored for each job. When a pipeline is
made, `air_bounds.c` cuts a copy of its vertex stage down to what the position depends on and writes that down as a
short list of operations. `rwa_render_draw` runs the list for the vertices of a small draw, all at once, and gives the
draw the rectangle they land in, one texel wider on every side, for a scissor. The picture is the same.

Each float that was rounded carries how far the GPU's own may be from it, since the driver regroups sums and the V3D's
divisions, roots and sines are approximations. The rectangle is widened by that. Where a rounding would decide more than
a number (the side of an `if`, a float made a whole number), the draw keeps its scissor.

So it does whenever something is in doubt, for one of these reasons (`enum rwa_bounds`, `air_metal.h`):

- the draw: points, lines, triangles filled with lines, more than 64 vertices over its instances, or a rectangle of its
  own of 128x128 texels or less;
- the job: it clears, or already draws as wide;
- the stage: it reads a texture, writes memory, picks a layer, or has an operation with no code here. Mesa's log names
  it when the pipeline is made (32 at most);
- its buffers: one is not mapped, the GPU was given one to write and the processor has not waited for it since, or a
  read falls outside;
- its vertices: one is not surely in front of the eye, is not a number, or is too far away; or together they are nearly
  as wide as the scissor.

The first draw of each kind has a line in Mesa's log. The precisions of the V3D's special functions are assumed, wider
than Vulkan's table asks for, and not measured.

`dtvmetal_bounds=0` in the boot arguments, or `RWA_BOUNDS=0` in the environment, turns it off. On softpipe, which has no
tiles, it is off unless `RWA_BOUNDS=1`. Tests: `tests/test_air_bounds.py` (the positions beside softpipe's own, and the
same pictures with and without for random draws).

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

What a later process finds of the variants (`dtvmetal_varcache=1`) is the configurations an earlier one met. In
`m27-hw-98` Safari's second launch found 31 of the first 64 variants of one pipeline, so the kept stage's identity
(`config_base_hash`) was the same in both; on the Mac the NIR it is made from is the same too, for QuartzCore's
functions, over nine processes, some with another allocator. What differs is the 52 bytes. A configuration leaves many
of them unread: over 60 drawn at random, changing a byte's low bit left the program as it was for 28 bytes of 52 on
average, and always for the last four. Two configurations that differ only there are two variants, in memory and on the
disk. Which bytes CoreAnimation changes from one launch to the next is not known yet: `dtvmetal_varlog=1` prints them.

### Translations kept on the disk (DarwinTV, 2026-12-23)

Making a pipeline is mostly translating its shaders: for `fixed_frag_lph_cpf`, with every feature on, 97 ms of 105 on an
M4, and nine tenths too for its small specialisations. Mesa's disk cache keeps the backend's part only. With
`dtvmetal_aircache=1` (`RWA_AIR_CACHE=1` on the Mac) beside `dtvmetal_cache=1`, `air_cache.c` keeps the translation in
the same cache: the NIR and the interface (`struct air_shader_info`). The same pipeline then takes 12.5 ms, of which 5.5
for the translation: the rest is `config_stage_keep`, which copies the stage and prepares its variants. Off by default.

- **Where it is looked for.** Render pipelines look in the process's own 32 translations first (`air_to_nir_kept`),
  then on the disk; compute pipelines on the disk. A translation that was made is compressed and written by Mesa's
  thread. No lock is held meanwhile. The GPU's screen has a cache already (v3d's); a software screen is given one.
- **The key** is a hash of all a translation depends on; the comment at the top of `air_cache.c` lists it. The
  translator's code is in it through the library's `LC_UUID`, which the linker makes from the contents: any change of
  `libdtv-air` starts afresh.
- **An entry** is a version, a blake3 of the rest, the interface field by field and the NIR as `nir_serialize` writes it.
  One that is short, altered, of another version or whose counts do not fit is a miss, said once, and is replaced. With
  a directory that cannot be written, or a full disk, every shader is translated, as without the cache. The hash is
  against accidents: whoever may write to the user's cache directory could write a good one, as with Mesa's own entries.
- **A field added** to one of the interface's structures has to be added to `air_cache.c`: an assertion of the
  structure's size fails, or, where the field fits in padding, a test that looks for its name.
- **Size.** An entry of the generic function takes 136 KB on the disk (410 KB before zlib; no build has zstd), one of a
  small specialisation less than 1 KB, a block of 4 KB. A hundred of the largest are 13.6 MB, a fifth of the cache's 64 MB.

`rwa_translation_stats` counts the translations the disk gave and those made, with the time of each; the driver's
`stats+` line ends with them. Tests: `tests/test_air_cache.py`.

<!-- REUSE-IgnoreEnd -->
