; A kernel with a device buffer and a THREADGROUP buffer, both metadata carrying no
; air.address_space entry: `out` is ptr addrspace(1) (device), `tg` is ptr addrspace(3)
; (threadgroup). In Metal, and in what Apple's compiler writes for it
; (xcrun --sdk macosx metal -S -emit-llvm), with the air.address_space pair taken out:
;
;     kernel void as_threadgroup(device uint *out [[buffer(0)]],
;                                threadgroup uint *tg [[threadgroup(0)]],
;                                uint tid [[thread_index_in_threadgroup]]) {
;         tg[tid] = tid + 1; out[tid] = tg[tid]; }
;
; The threadgroup buffer is written, read back and stored to the device buffer, so the
; words that come back say the round trip worked: out[tid] = tid + 1.
;
; air_metal_test cannot give a threadgroup buffer its length (it never calls
; rwa_threadgroup_memory_at), so this one is dispatched by tests/air_threadgroup_host.c,
; which gives index 0 64 bytes -- sixteen uints, one per thread of the 4x4x1 group.

source_filename = "as_threadgroup"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-darwin16.5.0"

define void @as_threadgroup(ptr addrspace(1) %out, ptr addrspace(3) %tg, i32 %tid) {
  %t = zext i32 %tid to i64
  %s = add i32 %tid, 1
  %gp = getelementptr inbounds i32, ptr addrspace(3) %tg, i64 %t
  store i32 %s, ptr addrspace(3) %gp, align 4
  %v = load i32, ptr addrspace(3) %gp, align 4
  %op = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %t
  store i32 %v, ptr addrspace(1) %op, align 4
  ret void
}

!air.kernel = !{!3}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 4, i32 0}
!2 = !{!"Metal", i32 2, i32 4, i32 0}
!3 = !{ptr @as_threadgroup, !4, !5}
!4 = !{}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"tg"}
!8 = !{i32 2, !"air.thread_index_in_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
