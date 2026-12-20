; A kernel whose buffer arguments' metadata carries NO air.address_space entry, as the
; older AIR (metallib 2.4) of the iOS Simulator's runtime libraries writes it. The address
; space comes from each argument's own pointer type: `in` is ptr addrspace(2) (constant),
; `out` is ptr addrspace(1) (device, written).
;
; In Metal, and in what Apple's compiler writes for it (xcrun --sdk macosx metal -S
; -emit-llvm), with the air.address_space pair taken out:
;
;     kernel void as_kernel(constant uint *in [[buffer(0)]],
;                           device uint *out [[buffer(1)]],
;                           uint tid [[thread_index_in_threadgroup]]) {
;         out[tid] = in[tid] + tid; }
;
; Run: air_metal_test as_kernel.bc as_kernel -- every buffer is 4096 bytes of 0xa5, so
; out[tid] = 0xa5a5a5a5 + tid and buffer 1's first words are a5a5a5a5, a5a5a5a6, ...
; as_kernel_with.ll is the same kernel WITH the entries and must give the same words.

source_filename = "as_kernel"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-darwin16.5.0"

define void @as_kernel(ptr addrspace(2) %in, ptr addrspace(1) %out, i32 %tid) {
  %t = zext i32 %tid to i64
  %ip = getelementptr inbounds i32, ptr addrspace(2) %in, i64 %t
  %v = load i32, ptr addrspace(2) %ip, align 4
  %s = add i32 %v, %tid
  %op = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %t
  store i32 %s, ptr addrspace(1) %op, align 4
  ret void
}

!air.kernel = !{!3}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 4, i32 0}
!2 = !{!"Metal", i32 2, i32 4, i32 0}
!3 = !{ptr @as_kernel, !4, !5}
!4 = !{}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"in"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!8 = !{i32 2, !"air.thread_index_in_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
