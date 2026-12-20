; A fragment function reading a constant buffer AND a device buffer, neither metadata
; carrying an air.address_space entry: `tint` is ptr addrspace(2) (constant), `gain` is
; ptr addrspace(1) (device). In Metal, and in what Apple's compiler writes for it
; (xcrun --sdk macosx metal -S -emit-llvm), with the air.address_space pairs taken out:
;
;     fragment float4 as_fragment(constant float4 &tint [[buffer(0)]],
;                                 device float4 *gain [[buffer(1)]]) {
;         return tint + gain[0]; }
;
; Drawn by air_metal_test --draw-vertex beside as_vertex.ll out of one .metallib
; container (see as_vertex.ll). The draw fills every fragment buffer with 48 bytes of
; (i * 7 + 13) & 0xff, so both reads see the same pattern and the pixel is twice the
; pattern's first float4 -- which tests/test_air_address_space.py computes in Python.

source_filename = "as_fragment"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-darwin16.5.0"

define <4 x float> @as_fragment(ptr addrspace(2) %tint, ptr addrspace(1) %gain) {
  %t = load <4 x float>, ptr addrspace(2) %tint, align 16
  %g = load <4 x float>, ptr addrspace(1) %gain, align 16
  %r = fadd <4 x float> %t, %g
  ret <4 x float> %r
}

!air.fragment = !{!0}
!air.version = !{!6}
!air.language_version = !{!7}
!0 = !{ptr @as_fragment, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!3 = !{!4, !5}
!4 = !{i32 0, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"tint"}
!5 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"gain"}
!6 = !{i32 2, i32 4, i32 0}
!7 = !{!"Metal", i32 2, i32 4, i32 0}
