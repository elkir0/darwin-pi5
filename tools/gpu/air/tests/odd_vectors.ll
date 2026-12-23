; Vectors of a length NIR does not have (it has 1 to 5, 8 and 16 components). LLVM's InstCombine makes them
; itself: ushort(p.z) of a uint3 p is lane 4 of a <6 x i16>. Each thread reads the 64 bytes at `ins` that are its
; own and writes the 64 at `outs`. From Project Malum's tests/graphics/air-unit/odd_vectors.ll (commit 4c33a2c,
; MIT), with a thread's own data and further kernels; run by tests/test_air_odd_vectors.py.

source_filename = "odd_vectors"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

; ushort3(p) of a uint3 p, as InstCombine writes it
define void @odd_halves(ptr addrspace(2) %ins, ptr addrspace(1) %outs, i32 %tid) {
  %t = zext i32 %tid to i64
  %in = getelementptr inbounds [16 x i32], ptr addrspace(2) %ins, i64 %t
  %out = getelementptr inbounds [16 x i32], ptr addrspace(1) %outs, i64 %t
  %x = load <3 x i32>, ptr addrspace(2) %in, align 16
  %h = bitcast <3 x i32> %x to <6 x i16>
  %y = shufflevector <6 x i16> %h, <6 x i16> poison, <3 x i32> <i32 0, i32 2, i32 4>
  store <3 x i16> %y, ptr addrspace(1) %out, align 8
  ret void
}

define void @odd_last(ptr addrspace(2) %ins, ptr addrspace(1) %outs, i32 %tid) {
  %t = zext i32 %tid to i64
  %in = getelementptr inbounds [16 x i32], ptr addrspace(2) %ins, i64 %t
  %out = getelementptr inbounds [16 x i32], ptr addrspace(1) %outs, i64 %t
  %x = load <3 x i32>, ptr addrspace(2) %in, align 16
  %h = bitcast <3 x i32> %x to <6 x i16>
  %y = extractelement <6 x i16> %h, i64 4
  store i16 %y, ptr addrspace(1) %out, align 2
  ret void
}

define void @odd_build(ptr addrspace(2) %ins, ptr addrspace(1) %outs, i32 %tid) {
  %t = zext i32 %tid to i64
  %in = getelementptr inbounds [16 x i32], ptr addrspace(2) %ins, i64 %t
  %out = getelementptr inbounds [16 x i32], ptr addrspace(1) %outs, i64 %t
  %w = load <3 x i32>, ptr addrspace(2) %in, align 16
  %e0 = extractelement <3 x i32> %w, i64 0
  %e1 = extractelement <3 x i32> %w, i64 1
  %e2 = extractelement <3 x i32> %w, i64 2
  %t0 = trunc i32 %e0 to i16
  %t1 = trunc i32 %e1 to i16
  %t2 = trunc i32 %e2 to i16
  %v0 = insertelement <6 x i16> <i16 1, i16 2, i16 3, i16 4, i16 5, i16 6>, i16 %t0, i64 1
  %v1 = insertelement <6 x i16> %v0, i16 %t1, i64 3
  %v2 = insertelement <6 x i16> %v1, i16 %t2, i64 4
  %y = bitcast <6 x i16> %v2 to <3 x i32>
  store <3 x i32> %y, ptr addrspace(1) %out, align 16
  ret void
}

define void @odd_constant(ptr addrspace(2) %ins, ptr addrspace(1) %outs, i32 %tid) {
  %t = zext i32 %tid to i64
  %in = getelementptr inbounds [16 x i32], ptr addrspace(2) %ins, i64 %t
  %out = getelementptr inbounds [16 x i32], ptr addrspace(1) %outs, i64 %t
  %x = load <7 x i32>, ptr addrspace(2) %in, align 4
  %y = add <7 x i32> %x, <i32 1, i32 2, i32 3, i32 4, i32 5, i32 6, i32 7>
  store <7 x i32> %y, ptr addrspace(1) %out, align 4
  ret void
}

; what follows the vector in memory is not its own: the four words after it stay
define void @odd_zero(ptr addrspace(2) %ins, ptr addrspace(1) %outs, i32 %tid) {
  %t = zext i32 %tid to i64
  %in = getelementptr inbounds [16 x i32], ptr addrspace(2) %ins, i64 %t
  %out = getelementptr inbounds [16 x i32], ptr addrspace(1) %outs, i64 %t
  %x = load i16, ptr addrspace(2) %in, align 2
  %y = insertelement <6 x i16> zeroinitializer, i16 %x, i64 1
  %after = getelementptr inbounds i32, ptr addrspace(1) %out, i64 3
  store <4 x i32> <i32 -1, i32 -2, i32 -3, i32 -4>, ptr addrspace(1) %after, align 4
  store <6 x i16> %y, ptr addrspace(1) %out, align 2
  ret void
}

define void @odd_local(ptr addrspace(2) %ins, ptr addrspace(1) %outs, i32 %tid) {
  %t = zext i32 %tid to i64
  %in = getelementptr inbounds [16 x i32], ptr addrspace(2) %ins, i64 %t
  %out = getelementptr inbounds [16 x i32], ptr addrspace(1) %outs, i64 %t
  %a = alloca [4 x i32], align 16
  %x = load <3 x i32>, ptr addrspace(2) %in, align 16
  store <4 x i32> <i32 -1, i32 -2, i32 -3, i32 -4>, ptr %a, align 16
  store <3 x i32> %x, ptr %a, align 16
  %h = load <6 x i16>, ptr %a, align 16
  %s = shufflevector <6 x i16> %h, <6 x i16> zeroinitializer, <6 x i32> <i32 5, i32 4, i32 3, i32 6, i32 1, i32 0>
  store <6 x i16> %s, ptr %a, align 16
  %y = load <4 x i32>, ptr %a, align 16
  store <4 x i32> %y, ptr addrspace(1) %out, align 16
  ret void
}

; the second input's lanes start at 6, whatever holds the first
define void @odd_join(ptr addrspace(2) %ins, ptr addrspace(1) %outs, i32 %tid) {
  %t = zext i32 %tid to i64
  %in = getelementptr inbounds [16 x i32], ptr addrspace(2) %ins, i64 %t
  %out = getelementptr inbounds [16 x i32], ptr addrspace(1) %outs, i64 %t
  %x = load <3 x i32>, ptr addrspace(2) %in, align 16
  %p = getelementptr inbounds i32, ptr addrspace(2) %in, i64 3
  %z = load <3 x i32>, ptr addrspace(2) %p, align 4
  %a = shufflevector <3 x i32> %x, <3 x i32> %z, <6 x i32> <i32 0, i32 1, i32 2, i32 3, i32 4, i32 5>
  %b = shufflevector <3 x i32> %x, <3 x i32> %z, <6 x i32> <i32 5, i32 4, i32 3, i32 2, i32 1, i32 0>
  %y = shufflevector <6 x i32> %a, <6 x i32> %b, <4 x i32> <i32 5, i32 6, i32 11, i32 1>
  store <4 x i32> %y, ptr addrspace(1) %out, align 16
  ret void
}

define void @odd_long(ptr addrspace(2) %ins, ptr addrspace(1) %outs, i32 %tid) {
  %t = zext i32 %tid to i64
  %in = getelementptr inbounds [16 x i32], ptr addrspace(2) %ins, i64 %t
  %out = getelementptr inbounds [16 x i32], ptr addrspace(1) %outs, i64 %t
  %x = load <6 x i64>, ptr addrspace(2) %in, align 8
  %h = lshr <6 x i64> %x, <i64 32, i64 32, i64 32, i64 32, i64 32, i64 32>
  %y = trunc <6 x i64> %h to <6 x i32>
  store <6 x i32> %y, ptr addrspace(1) %out, align 4
  ret void
}

define void @odd_bytes(ptr addrspace(2) %ins, ptr addrspace(1) %outs, i32 %tid) {
  %t = zext i32 %tid to i64
  %in = getelementptr inbounds [16 x i32], ptr addrspace(2) %ins, i64 %t
  %out = getelementptr inbounds [16 x i32], ptr addrspace(1) %outs, i64 %t
  %x = load <9 x i8>, ptr addrspace(2) %in, align 1
  store <9 x i8> %x, ptr addrspace(1) %out, align 1
  ret void
}

; twelve lanes to six: neither is a size NIR has
define void @odd_repack(ptr addrspace(2) %ins, ptr addrspace(1) %outs, i32 %tid) {
  %t = zext i32 %tid to i64
  %in = getelementptr inbounds [16 x i32], ptr addrspace(2) %ins, i64 %t
  %out = getelementptr inbounds [16 x i32], ptr addrspace(1) %outs, i64 %t
  %x = load <3 x i32>, ptr addrspace(2) %in, align 16
  %b = bitcast <3 x i32> %x to <12 x i8>
  %s = shufflevector <12 x i8> %b, <12 x i8> poison, <12 x i32> <i32 11, i32 10, i32 9, i32 8, i32 7, i32 6, i32 5, i32 4, i32 3, i32 2, i32 1, i32 0>
  %y = bitcast <12 x i8> %s to <6 x i16>
  store <6 x i16> %y, ptr addrspace(1) %out, align 2
  ret void
}

define void @odd_phi(ptr addrspace(2) %ins, ptr addrspace(1) %outs, i32 %tid) {
entry:
  %t = zext i32 %tid to i64
  %in = getelementptr inbounds [16 x i32], ptr addrspace(2) %ins, i64 %t
  %out = getelementptr inbounds [16 x i32], ptr addrspace(1) %outs, i64 %t
  %x = load <3 x i32>, ptr addrspace(2) %in, align 16
  %h = bitcast <3 x i32> %x to <6 x i16>
  %odd = and i32 %tid, 1
  %c = icmp eq i32 %odd, 0
  br i1 %c, label %then, label %end
then:
  %k = shufflevector <6 x i16> %h, <6 x i16> <i16 11, i16 12, i16 13, i16 14, i16 15, i16 16>, <6 x i32> <i32 6, i32 1, i32 8, i32 3, i32 10, i32 5>
  br label %end
end:
  %y = phi <6 x i16> [ %k, %then ], [ %h, %entry ]
  store <6 x i16> %y, ptr addrspace(1) %out, align 2
  ret void
}

; a lane chosen at run time, read and written
define void @odd_index(ptr addrspace(2) %ins, ptr addrspace(1) %outs, i32 %tid) {
  %t = zext i32 %tid to i64
  %in = getelementptr inbounds [16 x i32], ptr addrspace(2) %ins, i64 %t
  %out = getelementptr inbounds [16 x i32], ptr addrspace(1) %outs, i64 %t
  %x = load <3 x i32>, ptr addrspace(2) %in, align 16
  %h = bitcast <3 x i32> %x to <6 x i16>
  %i = urem i32 %tid, 6
  %y = extractelement <6 x i16> %h, i32 %i
  %j = sub i32 5, %i
  %w = insertelement <6 x i16> %h, i16 %y, i32 %j
  store <6 x i16> %w, ptr addrspace(1) %out, align 2
  ret void
}

; read and written through a pointer to one of two buffers
define void @odd_choice(ptr addrspace(1) %ins, ptr addrspace(1) %outs, i32 %tid) {
  %t = zext i32 %tid to i64
  %in = getelementptr inbounds [16 x i32], ptr addrspace(1) %ins, i64 %t
  %out = getelementptr inbounds [16 x i32], ptr addrspace(1) %outs, i64 %t
  %odd = and i32 %tid, 1
  %c = icmp eq i32 %odd, 0
  %second = getelementptr inbounds i32, ptr addrspace(1) %out, i64 8
  %from = select i1 %c, ptr addrspace(1) %in, ptr addrspace(1) %second
  store <7 x i32> <i32 21, i32 22, i32 23, i32 24, i32 25, i32 26, i32 27>, ptr addrspace(1) %second, align 4
  %x = load <7 x i32>, ptr addrspace(1) %from, align 4
  %to = select i1 %c, ptr addrspace(1) %out, ptr addrspace(1) %in
  store <7 x i32> %x, ptr addrspace(1) %to, align 4
  ret void
}

; more lanes than NIR has: refused by name
define void @wide_17(ptr addrspace(2) %ins, ptr addrspace(1) %outs, i32 %tid) {
  %t = zext i32 %tid to i64
  %in = getelementptr inbounds [16 x i32], ptr addrspace(2) %ins, i64 %t
  %out = getelementptr inbounds [16 x i32], ptr addrspace(1) %outs, i64 %t
  %x = load <4 x i32>, ptr addrspace(2) %in, align 16
  %w = shufflevector <4 x i32> %x, <4 x i32> poison, <17 x i32> <i32 0, i32 1, i32 2, i32 3, i32 0, i32 1, i32 2, i32 3, i32 0, i32 1, i32 2, i32 3, i32 0, i32 1, i32 2, i32 3, i32 1>
  %y = shufflevector <17 x i32> %w, <17 x i32> poison, <2 x i32> <i32 16, i32 3>
  store <2 x i32> %y, ptr addrspace(1) %out, align 8
  ret void
}

; an operation that reads every lane, which no Metal library asks of so many: refused by name
define void @dot_6(ptr addrspace(2) %ins, ptr addrspace(1) %outs, i32 %tid) {
  %x = load <6 x float>, ptr addrspace(2) %ins, align 4
  %y = call float @air.dot.v6f32(<6 x float> %x, <6 x float> %x)
  store float %y, ptr addrspace(1) %outs, align 4
  ret void
}

declare float @air.dot.v6f32(<6 x float>, <6 x float>)

!air.kernel = !{!0, !1, !2, !3, !4, !5, !6, !7, !8, !9, !10, !11, !12, !13, !23}
!air.version = !{!14}
!air.language_version = !{!15}
!0 = !{ptr @odd_halves, !16, !17}
!1 = !{ptr @odd_last, !16, !17}
!2 = !{ptr @odd_build, !16, !17}
!3 = !{ptr @odd_constant, !16, !17}
!4 = !{ptr @odd_zero, !16, !17}
!5 = !{ptr @odd_local, !16, !17}
!6 = !{ptr @odd_join, !16, !17}
!7 = !{ptr @odd_long, !16, !17}
!8 = !{ptr @odd_bytes, !16, !17}
!9 = !{ptr @odd_repack, !16, !17}
!10 = !{ptr @odd_phi, !16, !17}
!11 = !{ptr @odd_index, !16, !17}
!12 = !{ptr @odd_choice, !16, !18}
!13 = !{ptr @wide_17, !16, !17}
!14 = !{i32 2, i32 9, i32 0}
!15 = !{!"Metal", i32 4, i32 1, i32 0}
!16 = !{}
!17 = !{!19, !21, !22}
!18 = !{!20, !21, !22}
!19 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"ins"}
!20 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"ins"}
!21 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"outs"}
!22 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
!23 = !{ptr @dot_6, !16, !17}
