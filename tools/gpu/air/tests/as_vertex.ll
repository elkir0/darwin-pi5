; A vertex function whose constant buffer argument's metadata carries no
; air.address_space entry: `corners` is ptr addrspace(2). In Metal, and in what Apple's
; compiler writes for it (xcrun --sdk macosx metal -S -emit-llvm), with the
; air.address_space pair taken out:
;
;     vertex float4 as_vertex(constant float4 *corners [[buffer(0)]],
;                             uint vid [[vertex_id]]) {
;         return corners[vid]; }
;
; Drawn by air_metal_test --draw-vertex beside as_fragment.ll, packed with it into one
; .metallib container (tests/test_air_address_space.py packs the two modules: a bare
; module is one entry point, and a draw needs two). The draw fills a supplied vertex
; stage's buffer 0 with the four clip-space corners of its quad, one float4 each, so
; this shader emits exactly that quad and covers the whole 4x4 attachment.

source_filename = "as_vertex"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-darwin16.5.0"

define <4 x float> @as_vertex(ptr addrspace(2) %corners, i32 %vid) {
  %v = zext i32 %vid to i64
  %p = getelementptr inbounds <4 x float>, ptr addrspace(2) %corners, i64 %v
  %c = load <4 x float>, ptr addrspace(2) %p, align 16
  ret <4 x float> %c
}

!air.vertex = !{!0}
!air.version = !{!6}
!air.language_version = !{!7}
!0 = !{ptr @as_vertex, !1, !3}
!1 = !{!2}
!2 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!3 = !{!4, !5}
!4 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"corners"}
!5 = !{i32 1, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!6 = !{i32 2, i32 4, i32 0}
!7 = !{!"Metal", i32 2, i32 4, i32 0}
