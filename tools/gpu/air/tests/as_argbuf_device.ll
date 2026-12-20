; The same argument buffer as as_argbuf_constant.ll, but the set arrives as
; ptr addrspace(1) -- DEVICE -- and the kernel writes the value through the set, reads it
; back and stores it to the device buffer. The set's metadata carries no
; air.address_space entry, so the pointer type is what says the set's own buffer is a
; device buffer and not constant memory (a store into constant memory is refused).
;
; In Metal, and in what Apple's compiler writes for it
; (xcrun --sdk macosx metal -S -emit-llvm), with the air.address_space pair taken out:
;
;     struct asSet { int v[16] [[id(0)]]; };
;     kernel void as_argbuf_device(device asSet &set [[buffer(0)]],
;                                  device uint *out [[buffer(1)]],
;                                  uint tid [[thread_index_in_threadgroup]]) {
;         set.v[tid] = set.v[tid] + tid; out[tid] = set.v[tid]; }
;
; Run: air_metal_test as_argbuf_device.bc as_argbuf_device -- buffers of 0xa5, so
; set.v[tid] and out[tid] both come back as 0xa5a5a5a5 + tid; each thread has its own
; slot of the sixteen, so nothing races. as_argbuf_device_with.ll is the same kernel
; WITH the entry and must give the same words.

source_filename = "as_argbuf_device"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-darwin16.5.0"

%struct.asSet = type { [16 x i32] }

define void @as_argbuf_device(ptr addrspace(1) %set, ptr addrspace(1) %out, i32 %tid) {
  %t = zext i32 %tid to i64
  %q = getelementptr inbounds %struct.asSet, ptr addrspace(1) %set, i64 0, i32 0, i64 %t
  %v = load i32, ptr addrspace(1) %q, align 4
  %s = add i32 %v, %tid
  store i32 %s, ptr addrspace(1) %q, align 4
  %w = load i32, ptr addrspace(1) %q, align 4
  %op = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %t
  store i32 %w, ptr addrspace(1) %op, align 4
  ret void
}

!air.kernel = !{!3}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 4, i32 0}
!2 = !{!"Metal", i32 2, i32 4, i32 0}
!3 = !{ptr @as_argbuf_device, !4, !5}
!4 = !{}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.indirect_buffer", !"air.buffer_size", i32 64, !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.struct_type_info", !9, !"air.arg_type_size", i32 64, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"asSet", !"air.arg_name", !"set"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!8 = !{i32 2, !"air.thread_index_in_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
!9 = !{i32 0, i32 4, i32 16, !"int", !"v", !"air.indirect_argument", !10}
!10 = !{i32 0, !"air.indirect_constant", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"int", !"air.arg_name", !"v"}
