; Origin: Project Malum, shuffle.ll (commit "main of 2026-12-25")
; SPDX-License-Identifier: MIT
; air2nir unit cases: shuffles whose result is longer than Metal's own vectors. NIR has vectors of 1 to 5, 8 and
; 16 components; lengths between them are kept in the next longer one, longer ones must be refused, not end the app
; that brought the shader.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

define void @shuffle_6(ptr addrspace(1) %a, ptr addrspace(1) %o, i32 %t) {
  %v = load <4 x float>, ptr addrspace(1) %a, align 16
  %w = shufflevector <4 x float> %v, <4 x float> poison, <6 x i32> <i32 0, i32 1, i32 2, i32 3, i32 0, i32 1>
  %x = extractelement <6 x float> %w, i32 %t
  store float %x, ptr addrspace(1) %o, align 4
  ret void
}

define void @shuffle_8(ptr addrspace(1) %a, ptr addrspace(1) %o, i32 %t) {
  %v = load <4 x float>, ptr addrspace(1) %a, align 16
  %w = shufflevector <4 x float> %v, <4 x float> poison, <8 x i32> <i32 0, i32 1, i32 2, i32 3, i32 0, i32 1, i32 2, i32 3>
  %x = extractelement <8 x float> %w, i32 %t
  store float %x, ptr addrspace(1) %o, align 4
  ret void
}

define void @shuffle_32(ptr addrspace(1) %a, ptr addrspace(1) %o, i32 %t) {
  %v = load <4 x float>, ptr addrspace(1) %a, align 16
  %w = shufflevector <4 x float> %v, <4 x float> poison, <32 x i32> <i32 0, i32 1, i32 2, i32 3, i32 0, i32 1, i32 2, i32 3, i32 0, i32 1, i32 2, i32 3, i32 0, i32 1, i32 2, i32 3, i32 0, i32 1, i32 2, i32 3, i32 0, i32 1, i32 2, i32 3, i32 0, i32 1, i32 2, i32 3, i32 0, i32 1, i32 2, i32 3>
  %x = extractelement <32 x float> %w, i32 %t
  store float %x, ptr addrspace(1) %o, align 4
  ret void
}

!air.kernel = !{!0, !1, !2}
!0 = !{ptr @shuffle_6, !3, !4}
!1 = !{ptr @shuffle_8, !3, !4}
!2 = !{ptr @shuffle_32, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"a"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"o"}
!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"t"}
