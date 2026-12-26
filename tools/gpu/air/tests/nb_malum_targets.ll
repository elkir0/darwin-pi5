; Origin: Project Malum, targets.ll (commit "main of 2026-12-25")
; SPDX-License-Identifier: MIT
; Colour outputs of each kind, and a vertex function that writes a buffer (transform feedback).
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v128:128:128-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

define <4 x float> @plain_vertex(<4 x float> %p) {
  ret <4 x float> %p
}

define void @storing_vertex(ptr addrspace(1) %out, i32 %id, <4 x float> %p) {
  %i = zext i32 %id to i64
  %at = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 %i
  store <4 x float> %p, ptr addrspace(1) %at, align 16
  ret void
}

define <4 x float> @float_fragment() {
  ret <4 x float> <float 0.5, float 0.25, float 2.0, float 0.5>
}

define <4 x i32> @int_fragment() {
  ret <4 x i32> <i32 -3, i32 4, i32 5, i32 6>
}

define <4 x i32> @uint_fragment() {
  ret <4 x i32> <i32 3, i32 4, i32 5, i32 1>
}

define <{ float, i32 }> @stencil_fragment() {
  ret <{ float, i32 }> <{ float 0.25, i32 165 }>
}

!air.vertex = !{!0, !1}
!air.fragment = !{!2, !3, !4, !20}
!0 = !{ptr @plain_vertex, !5, !6}
!1 = !{ptr @storing_vertex, !9, !7}
!2 = !{ptr @float_fragment, !8, !9}
!3 = !{ptr @int_fragment, !10, !9}
!4 = !{ptr @uint_fragment, !11, !9}
!5 = !{!12}
!6 = !{!13}
!7 = !{!14, !15, !16}
!8 = !{!17}
!9 = !{}
!10 = !{!18}
!11 = !{!19}
!12 = !{!"air.position", !"air.arg_type_name", !"float4"}
!13 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
!14 = !{i32 0, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!15 = !{i32 1, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"id"}
!16 = !{i32 2, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
!17 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!18 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"int4"}
!20 = !{ptr @stencil_fragment, !21, !9}
!21 = !{!22, !23}
!22 = !{!"air.depth", !"air.depth_qualifier", !"air.any", !"air.arg_type_name", !"float"}
!23 = !{!"air.stencil", !"air.arg_type_name", !"uint"}
!19 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"uint4"}
