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
