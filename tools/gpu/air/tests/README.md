# AIR host test shader fixtures

LLVM IR (`.ll`) test inputs assembled to bitcode (`.bc`) with `llvm-as` and
executed by `build/gpu/host/air_metal_test` via `tests/test_air_host.py`.

## Provenance and licensing

Copied unchanged from `oosexgang/hakios-xnu-kernel` at commit `e72c3ed`
(`components/metal/tools/air/`, MIT licence, Copyright (c) 2026 HakiOS
contributors):

- `argbuf_set.ll` — fragment shader using a 5-member argument buffer (`--argbufs`, `--draw-argbuf`)
- `argbuf_direct.ll` — direct-argument control shader matching `argbuf_set.ll` (`--draw-argbuf`)
- `fragpos.ll` — fragment shader outputting `[[position]]` (`--draw`)
- `rast_frag.ll` — solid red fragment shader (`--draw`)
- `rgb9e5.ll` — fragment shader testing `air.unpack.unorm.rgb9e5` and `air.pack.unorm.rgb9e5` (`--draw`)
- `buffer_compare.ll` — compute kernel comparing buffer contents (compute dispatch)
- `irem.ll` — compute kernel testing integer remainder (compute dispatch)

Authored for DarwinTV (MIT licence, Copyright (c) 2026 DarwinTV contributors)
to exercise the remaining `air_metal_test` suites without Apple `.metallib`
binaries:

- `sample2d.ll` — fragment shader sampling `texture2d<float>` slot 0 (`--draw-blend`, `--pixel-formats`)
- `bufcolor.ll` — fragment shader outputting `float4` from `[[buffer(0)]]` (`--draw-depth` depth + stencil)
- `rt2uint.ll` — fragment shader writing non-zero `uint4` to render target 2 (`--draw-index`)
- `image_write.ll` — compute kernel writing a constant `float4` to a write-only `texture2d<float, access::write>` at slot 0 (`--dispatch-image`)

Authored for darwin-pi5 (MIT licence) to exercise a buffer argument whose metadata
carries no `air.address_space` entry, as older AIR (metallib 2.4) writes it -- each is
what `xcrun --sdk macosx metal -S -emit-llvm` writes for the Metal source named in its
header, with the `air.address_space` pair taken out, so the address space comes from the
argument's own pointer type. Run by `tests/test_air_address_space.py`:

- `as_kernel.ll` — kernel, a constant buffer read (`ptr addrspace(2)`) and a device buffer written (`ptr addrspace(1)`), no entries (compute dispatch)
- `as_kernel_with.ll` — the same kernel WITH the `air.address_space` pairs; must give the same words
- `as_threadgroup.ll` — kernel, a device buffer and a threadgroup buffer (`ptr addrspace(3)`) written, read back and stored; dispatched by `tests/air_threadgroup_host.c`, which gives the length `air_metal_test` cannot
- `as_vertex.ll` + `as_fragment.ll` — a vertex function reading a constant buffer and a fragment function reading a constant and a device buffer, no entries; packed into one `.metallib` by the test for one `--draw-vertex`
- `as_argbuf_constant.ll` — kernel taking an argument buffer holding a value (`air.indirect_constant`), the set arriving as `ptr addrspace(2)`, no entry
- `as_argbuf_device.ll` — the same set arriving as `ptr addrspace(1)`, written through, read back and stored; no entry
- `as_argbuf_device_with.ll` — the same kernel WITH the entry; must give the same words
- `as_not_pointer.ll` / `as_not_pointer_with.ll` — an `air.buffer` argument that is an `i32`, without and with the entry; both refused as not a pointer
- `as_addrspace0.ll` / `as_addrspace4.ll` — buffer arguments whose pointer type is in address space 0 / 4, no entry; refused with the number

Authored for darwin-pi5 (MIT licence) to guard the four faults Project Malum's AIR unit-test
shaders found (build/ref-cases/RAPPORT.md, rows 5, 7, 8; Project Malum commit 94f0eb9, MIT).
Run by `tests/test_air_malum.py`:

- `facing_i8.ll` — fragment shader taking `[[front_facing]]` as an `i8`: the 1-bit boolean system
  value must be widened by `b2i8`, not `u2u8`, which asserts in the V3D compiler (nir_to_vir.c)
- `parr_device.ll` — a local array of two device pointers read at a run-time index; compiles and runs
- `parr_two_kinds.ll` — two local arrays, one of device and one of threadgroup pointers; compiles and runs
- `parr_mixed.ll` — ONE local array holding both a device and a threadgroup pointer, read back at a
  run-time index; refused with a sentence, which a load cannot tell the two memories apart

Authored for darwin-pi5 (MIT licence) to test the iteration cap of `air_cap_loops`
(tools/gpu/air/air_to_nir.c), each what `xcrun --sdk macosx metal -S -emit-llvm` writes for
the Metal source named in its header. Run by `tests/test_air_loop_cap.py`, which packs them
into one `.metallib` per fragment and draws them with `v3d-dryrun` (`V3D_DEBUG=shaderdb`):

- `caploop_vs.ll` — the vertex half of the two draws: a quad from `[[vertex_id]]` alone
- `caploop3x3.ll` — fragment shader whose only loops have a constant trip count (a 3x3
  nested loop of texture samples, like Chess's shadow filter): unrolled when the cap spares
  the loops Mesa's loop analysis proves bounded, rolled with the cap on every loop
- `caploopbuf.ll` — fragment shader whose loop trip count is read from a buffer: keeps its
  cap either way

From Project Malum's `tests/graphics/air-unit/` (MIT licence, Copyright (c) 2026 cam396), with further
kernels written for darwin-pi5 (MIT licence). Each file holds several kernels, which
`tests/air_kernels.py: assemble_kernels` assembles one module at a time:

- `buffer_alignment.ll` (commit 78ab025) — `float4`s copied through float pointers that AIR calls 16-byte
  aligned, 20 bytes apart and 16 bytes apart, in device, constant and threadgroup memory: the V3D wraps a
  vector at a multiple of 16 bytes, so only the second kind may stay one access. Run by
  `tests/test_air_alignment.py`
- `odd_vectors.ll` (commit 4c33a2c) — vectors of 6, 7, 9 and 12 lanes, which NIR does not have: loads, stores,
  shuffles, bitcasts, constants, a phi, a lane chosen at run time, a pointer to one of two buffers; `wide_17`
  has more lanes than NIR's longest vector and is refused by name. Run by `tests/test_air_odd_vectors.py`,
  which also gives the file to this Mac's own GPU

From Project Malum (`ref/malum/`, commit "main of 2026-12-25", MIT licence) and Pectin
(`ref/pectin/`, commit "main of 2026-12-25", MIT licence), run by `tests/test_air_neighbours.py`:

- `nb_varyings.ll` — Project Malum (`varyings.ll`): 11 vertex/fragment pairs passing `bool`, `bool3`, `char`, `uchar`, `uchar4`, `short2`, `ushort`, `int`, `uint3`, `half2`, and `float4` varyings
- `nb_values.ll` — Project Malum (`values.ll`): 11 kernels testing `ctz`, `clz`, `popcount` (8/16/32/64-bit scalar and vector) and `round` (`f32`, `f16`, `v4f16`) with element-aligned loads/stores
- `nb_read.ll` — Pectin (`read.ll`): 14 kernels testing `read()` with and without `air.get_read_sampler()` across 2D, 2D-i16, 2D-array, 3D, cube, 2D-MS, and depth2D textures
- `nb_argument_buffer.ll` — Pectin (`argument_buffer.ll`): buffer addresses, textures, and samplers inside argument buffers (`pointer_kernel`, `pointer_vertex`, `plain_vertex`, `plain_fragment`, `texture_fragment`, `indexed_fragment`)
- `nb_pectin_targets.ll` — Pectin (`targets.ll`): `amplified_vertex` (`air.amplification_id`/`air.amplification_count`) and `texture_fragment` targeting `RG11B10Float`
- `nb_malum_targets.ll` — Project Malum (`targets.ll`): `plain_vertex`, `storing_vertex` (vertex buffer write), and `float_fragment`, `int_fragment`, `uint_fragment`, `stencil_fragment` colour/depth-stencil outputs
- `nb_mix.ll` — Project Malum (`mix.ll`): `mix_float` and `mix_half` covering vector, scalar-factor, constant-factor, and scalar `air.mix`
- `nb_alloca_select.ll` — Project Malum (`alloca_select.ll`): pointer `select`/`phi` across local arrays (`alloca_select`, `alloca_phi`, `alloca_select_ptrs`, `alloca_select_tg`, `alloca_phi_tg`, `alloca_ptrs_late`)
- `nb_ptr_int.ll` — Project Malum (`ptr_int.ll`): `ptrtoint`/`inttoptr` cases (`ptr_int_tg_null`, `ptr_int_device`, `ptr_int_tg_align`, `ptr_int_unrelated`)
- `nb_address_space.ll` — Pectin (`address_space.ll`): buffer arguments without `air.address_space` metadata (`space_fragment`, `space_kernel`, `space_none`)
- `nb_shuffle.ll` — Project Malum (`shuffle.ll`): wide `shufflevector` lengths (`shuffle_6`, `shuffle_8`, `shuffle_32`)
- `nb_clip.ll` — Project Malum (`clip.ll`): 6 clip distances and `extract_bits` (`clip_vertex`, `clip_fragment`), packed `float2`+`ushort2` vertex fetch (`packed_vertex`), `depth_fragment`, and `facing_fragment`
- `nb_indirect.ll` — Project Malum (`indirect.ll`): ANGLE/MoltenVK-style argument buffers with gapped IDs (`indirect_vertex`, `indirect_fragment`, `indirect_dynamic`, `indirect_value`, `texture_vertex`, `texture_fragment`, `sampler_fragment`) and `samples_fragment` (`get_num_samples`)
- `nb_texture_fence.ll` — Project Malum (`texture_fence.ll`): read-write `texture2d<uint>` with `air.fence_texture_2d` (`fence_twice`, `fence_loop`)
