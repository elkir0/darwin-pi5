; float4s read and written through float pointers, as MetalPerformanceShaders' convolutions do; the code calls every
; one of them 16-byte aligned, whatever the address. The ones "apart_20" are 20 bytes apart, so that most cross a
; multiple of 16, where V3D's vector accesses wrap; the ones "apart_16" are where the code says. From Project Malum's
; tests/graphics/air-unit/buffer_alignment.ll (commit 78ab025, MIT), with constant memory at 16, float2 and
; threadgroup memory added; run by tests/test_air_alignment.py.

source_filename = "buffer_alignment"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

define void @device_apart_20(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
  %k = and i32 %tid, 63
  %t = zext i32 %k to i64
  %i0 = xor i64 %t, 1
  %i = mul nuw nsw i64 %i0, 5
  %pin = getelementptr inbounds float, ptr addrspace(1) %in, i64 %i
  %v = load <4 x float>, ptr addrspace(1) %pin, align 16
  %o = mul nuw nsw i64 %t, 5
  %pout = getelementptr inbounds float, ptr addrspace(1) %out, i64 %o
  store <4 x float> %v, ptr addrspace(1) %pout, align 16
  ret void
}

define void @constant_apart_20(ptr addrspace(2) %in, ptr addrspace(1) %out, i32 %tid) {
  %k = and i32 %tid, 63
  %t = zext i32 %k to i64
  %i0 = xor i64 %t, 1
  %i = mul nuw nsw i64 %i0, 5
  %pin = getelementptr inbounds float, ptr addrspace(2) %in, i64 %i
  %v = load <4 x float>, ptr addrspace(2) %pin, align 16
  %o = mul nuw nsw i64 %t, 5
  %pout = getelementptr inbounds float, ptr addrspace(1) %out, i64 %o
  store <4 x float> %v, ptr addrspace(1) %pout, align 16
  ret void
}

define void @device_apart_16(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
  %k = and i32 %tid, 63
  %t = zext i32 %k to i64
  %i0 = xor i64 %t, 1
  %i = mul nuw nsw i64 %i0, 4
  %pin = getelementptr inbounds float, ptr addrspace(1) %in, i64 %i
  %v = load <4 x float>, ptr addrspace(1) %pin, align 16
  %o = mul nuw nsw i64 %t, 4
  %pout = getelementptr inbounds float, ptr addrspace(1) %out, i64 %o
  store <4 x float> %v, ptr addrspace(1) %pout, align 16
  ret void
}

define void @constant_apart_16(ptr addrspace(2) %in, ptr addrspace(1) %out, i32 %tid) {
  %k = and i32 %tid, 63
  %t = zext i32 %k to i64
  %i0 = xor i64 %t, 1
  %i = mul nuw nsw i64 %i0, 4
  %pin = getelementptr inbounds float, ptr addrspace(2) %in, i64 %i
  %v = load <4 x float>, ptr addrspace(2) %pin, align 16
  %o = mul nuw nsw i64 %t, 4
  %pout = getelementptr inbounds float, ptr addrspace(1) %out, i64 %o
  store <4 x float> %v, ptr addrspace(1) %pout, align 16
  ret void
}

define void @pairs_apart_12(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
  %k = and i32 %tid, 63
  %t = zext i32 %k to i64
  %i0 = xor i64 %t, 1
  %i = mul nuw nsw i64 %i0, 3
  %pin = getelementptr inbounds float, ptr addrspace(1) %in, i64 %i
  %v = load <2 x float>, ptr addrspace(1) %pin, align 8
  %o = mul nuw nsw i64 %t, 3
  %pout = getelementptr inbounds float, ptr addrspace(1) %out, i64 %o
  store <2 x float> %v, ptr addrspace(1) %pout, align 8
  ret void
}

; 64 bytes of threadgroup memory: a float4 at float 1, 2 or 3 of it
define void @threadgroup_unaligned(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid, ptr addrspace(3) %tg) {
  %k = and i32 %tid, 63
  %t = zext i32 %k to i64
  %i = mul nuw nsw i64 %t, 4
  %pin = getelementptr inbounds float, ptr addrspace(1) %in, i64 %i
  %v = load <4 x float>, ptr addrspace(1) %pin, align 16
  %r = urem i64 %t, 3
  %j = add nuw nsw i64 %r, 1
  store <4 x float> zeroinitializer, ptr addrspace(3) %tg, align 16
  %next = getelementptr inbounds float, ptr addrspace(3) %tg, i64 4
  store <4 x float> zeroinitializer, ptr addrspace(3) %next, align 16
  %at = getelementptr inbounds float, ptr addrspace(3) %tg, i64 %j
  store <4 x float> %v, ptr addrspace(3) %at, align 16
  call void @air.wg.barrier(i32 2, i32 1)
  %w0 = load <4 x float>, ptr addrspace(3) %tg, align 16
  %w1 = load <4 x float>, ptr addrspace(3) %at, align 16
  %pout = getelementptr inbounds [8 x float], ptr addrspace(1) %out, i64 %t
  store <4 x float> %w0, ptr addrspace(1) %pout, align 16
  %pout1 = getelementptr inbounds <4 x float>, ptr addrspace(1) %pout, i64 1
  store <4 x float> %w1, ptr addrspace(1) %pout1, align 16
  ret void
}

declare void @air.wg.barrier(i32, i32)

!air.kernel = !{!0, !1, !2, !3, !4, !5}
!air.version = !{!6}
!air.language_version = !{!7}
!0 = !{ptr @device_apart_20, !8, !9}
!1 = !{ptr @constant_apart_20, !8, !10}
!2 = !{ptr @device_apart_16, !8, !9}
!3 = !{ptr @constant_apart_16, !8, !10}
!4 = !{ptr @pairs_apart_12, !8, !9}
!5 = !{ptr @threadgroup_unaligned, !8, !11}
!6 = !{i32 2, i32 9, i32 0}
!7 = !{!"Metal", i32 4, i32 1, i32 0}
!8 = !{}
!9 = !{!12, !14, !15}
!10 = !{!13, !14, !15}
!11 = !{!12, !14, !15, !16}
!12 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"in"}
!13 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"in"}
!14 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!15 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
!16 = !{i32 3, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"tg"}
