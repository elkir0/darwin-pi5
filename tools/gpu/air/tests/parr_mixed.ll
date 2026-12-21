; ONE local array of generic pointers holding BOTH a device pointer and a threadgroup
; pointer, read back at a run-time index as a device pointer: the load cannot tell which
; memory the index picks, and reads the wrong one. Must be REFUSED.
; (Shape of Project Malum's ptr_array_mixed, MIT commit 94f0eb9; written for darwin-pi5.)
;
; Run: air_metal_test parr_mixed.bc parr_mixed -- refused with a sentence, exit 1

source_filename = "parr_mixed"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-darwin16.5.0"

@tg = internal addrspace(3) global [64 x float] undef, align 4

define void @parr_mixed(ptr addrspace(1) %a, ptr addrspace(1) %b, ptr addrspace(1) %out, i32 %tid) {
  %arr = alloca [2 x ptr], align 8
  %t = zext i32 %tid to i64
  %pa = getelementptr inbounds float, ptr addrspace(1) %a, i64 %t
  store ptr addrspace(1) %pa, ptr %arr, align 8
  %s1 = getelementptr inbounds [2 x ptr], ptr %arr, i64 0, i64 1
  store ptr addrspace(3) @tg, ptr %s1, align 8
  %i = and i64 %t, 1
  %si = getelementptr inbounds [2 x ptr], ptr %arr, i64 0, i64 %i
  %p = load ptr addrspace(1), ptr %si, align 8
  %v = load float, ptr addrspace(1) %p, align 4
  store float %v, ptr addrspace(1) %out, align 4
  ret void
}

!air.kernel = !{!0}
!air.version = !{!1}
!air.language_version = !{!2}
!0 = !{ptr @parr_mixed, !3, !4}
!1 = !{i32 2, i32 4, i32 0}
!2 = !{!"Metal", i32 2, i32 4, i32 0}
!3 = !{}
!4 = !{!5, !6, !7, !8}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"a"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"b"}
!7 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!8 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
