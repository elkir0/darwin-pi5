; Origin: Project Malum, alloca_select.ll (commit "main of 2026-12-25")
; SPDX-License-Identifier: MIT
; air2nir unit cases: one pointer select or phi over several thread arrays, as in Metal's
; 'cond ? &a[i] : &b[j]'. Such arrays share one thread-memory variable, each at its own offset.
;  @alloca_select:      adds 1000 through a pointer selected from two arrays
;  @alloca_phi:         adds 1 through a pointer phi over arrays of different sizes (12 and 16 bytes)
;  @alloca_select_ptrs: selects between two arrays that hold device buffer pointers
; These must be refused:
;  @alloca_select_tg:   a select between a thread array and threadgroup memory
;  @alloca_phi_tg:      a phi over a thread array and threadgroup memory
;  @alloca_ptrs_late:   a pointer into a second buffer stored in one of two grouped arrays after a
;                       pointer was loaded from the other (the load knows the first buffer only)
; Expected, thread_position_in_grid = 0, 1, 2, ...:
;    alloca_select (in[0] = 0):
;        out = 1001000, 11010001, 1021002, 11030003, then the same four again
;    alloca_phi (in[0] = 0):
;        out = 1000701, 5010001, 1020701, 5010000, 1000701, 5010002, ...
;        out[64 + tid] = tid at odd threads only
;    alloca_select_ptrs (in[i] = 100 + i, in2[i] = 1000 + i):
;        out = 100, 1001, 1002, 103, 104, 1005, 1006, 107, ...
; The arrays are indexed with a run-time index, so the cleanup passes (SROA) cannot fold them away.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

@tg = internal addrspace(3) global [4 x i32] undef, align 4

; a[i] = in[0] + i, b[i] = in[0] + 100 + i; *(tid & 1 ? &b[k] : &a[k]) += 1000 with k = tid & 3;
; out[tid] = a[k] + 10000 * b[k]
define void @alloca_select(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
  %a = alloca [4 x i32], align 4
  %b = alloca [4 x i32], align 4
  %x = load i32, ptr addrspace(1) %in, align 4
  %t = zext i32 %tid to i64
  %k = and i64 %t, 3
  %a1 = getelementptr inbounds [4 x i32], ptr %a, i64 0, i64 1
  %a2 = getelementptr inbounds [4 x i32], ptr %a, i64 0, i64 2
  %a3 = getelementptr inbounds [4 x i32], ptr %a, i64 0, i64 3
  %b1 = getelementptr inbounds [4 x i32], ptr %b, i64 0, i64 1
  %b2 = getelementptr inbounds [4 x i32], ptr %b, i64 0, i64 2
  %b3 = getelementptr inbounds [4 x i32], ptr %b, i64 0, i64 3
  %x1 = add i32 %x, 1
  %x2 = add i32 %x, 2
  %x3 = add i32 %x, 3
  %y0 = add i32 %x, 100
  %y1 = add i32 %x, 101
  %y2 = add i32 %x, 102
  %y3 = add i32 %x, 103
  store i32 %x, ptr %a, align 4
  store i32 %x1, ptr %a1, align 4
  store i32 %x2, ptr %a2, align 4
  store i32 %x3, ptr %a3, align 4
  store i32 %y0, ptr %b, align 4
  store i32 %y1, ptr %b1, align 4
  store i32 %y2, ptr %b2, align 4
  store i32 %y3, ptr %b3, align 4
  %pa = getelementptr inbounds [4 x i32], ptr %a, i64 0, i64 %k
  %pb = getelementptr inbounds [4 x i32], ptr %b, i64 0, i64 %k
  %bit = and i32 %tid, 1
  %odd = icmp ne i32 %bit, 0
  %p = select i1 %odd, ptr %pb, ptr %pa
  %v = load i32, ptr %p, align 4
  %w = add i32 %v, 1000
  store i32 %w, ptr %p, align 4
  %va = load i32, ptr %pa, align 4
  %vb = load i32, ptr %pb, align 4
  %m = mul i32 %vb, 10000
  %r = add i32 %va, %m
  %po = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %t
  store i32 %r, ptr addrspace(1) %po, align 4
  ret void
}

; a[i] = in[0] + i (3 words), b[i] = in[0] + 100 + i (4 words); i = tid % 3, k = tid & 3;
; odd threads: b[k] = in[0] + 500, out[64 + tid] = tid, p = &b[k]; even: a[i] = in[0] + 700, p = &a[i];
; *p += 1; out[tid] = a[i] + 10000 * b[k]
define void @alloca_phi(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
entry:
  %a = alloca [3 x i32], align 4
  %b = alloca [4 x i32], align 4
  %x = load i32, ptr addrspace(1) %in, align 4
  %t = zext i32 %tid to i64
  %i = urem i64 %t, 3
  %k = and i64 %t, 3
  %a1 = getelementptr inbounds [3 x i32], ptr %a, i64 0, i64 1
  %a2 = getelementptr inbounds [3 x i32], ptr %a, i64 0, i64 2
  %b1 = getelementptr inbounds [4 x i32], ptr %b, i64 0, i64 1
  %b2 = getelementptr inbounds [4 x i32], ptr %b, i64 0, i64 2
  %b3 = getelementptr inbounds [4 x i32], ptr %b, i64 0, i64 3
  %x1 = add i32 %x, 1
  %x2 = add i32 %x, 2
  %y0 = add i32 %x, 100
  %y1 = add i32 %x, 101
  %y2 = add i32 %x, 102
  %y3 = add i32 %x, 103
  store i32 %x, ptr %a, align 4
  store i32 %x1, ptr %a1, align 4
  store i32 %x2, ptr %a2, align 4
  store i32 %y0, ptr %b, align 4
  store i32 %y1, ptr %b1, align 4
  store i32 %y2, ptr %b2, align 4
  store i32 %y3, ptr %b3, align 4
  %pa = getelementptr inbounds [3 x i32], ptr %a, i64 0, i64 %i
  %pb = getelementptr inbounds [4 x i32], ptr %b, i64 0, i64 %k
  %bit = and i32 %tid, 1
  %odd = icmp ne i32 %bit, 0
  br i1 %odd, label %left, label %right

left:
  %x500 = add i32 %x, 500
  store i32 %x500, ptr %pb, align 4
  %t64 = add i64 %t, 64
  %pm = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %t64
  store i32 %tid, ptr addrspace(1) %pm, align 4
  br label %join

right:
  %x700 = add i32 %x, 700
  store i32 %x700, ptr %pa, align 4
  br label %join

join:
  %p = phi ptr [ %pb, %left ], [ %pa, %right ]
  %v = load i32, ptr %p, align 4
  %w = add i32 %v, 1
  store i32 %w, ptr %p, align 4
  %va = load i32, ptr %pa, align 4
  %vb = load i32, ptr %pb, align 4
  %m = mul i32 %vb, 10000
  %r = add i32 %va, %m
  %po = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %t
  store i32 %r, ptr addrspace(1) %po, align 4
  ret void
}

; a = { &in[tid], &in2[tid] }, b = { &in2[tid], &in[tid] }; out[tid] = **(tid & 2 ? &b[k] : &a[k]) with
; k = tid & 1
define void @alloca_select_ptrs(ptr addrspace(1) %in, ptr addrspace(1) %out, ptr addrspace(1) %in2, i32 %tid) {
  %a = alloca [2 x ptr addrspace(1)], align 8
  %b = alloca [2 x ptr addrspace(1)], align 8
  %t = zext i32 %tid to i64
  %k = and i64 %t, 1
  %p1 = getelementptr inbounds i32, ptr addrspace(1) %in, i64 %t
  %p2 = getelementptr inbounds i32, ptr addrspace(1) %in2, i64 %t
  %a1 = getelementptr inbounds [2 x ptr addrspace(1)], ptr %a, i64 0, i64 1
  %b1 = getelementptr inbounds [2 x ptr addrspace(1)], ptr %b, i64 0, i64 1
  store ptr addrspace(1) %p1, ptr %a, align 8
  store ptr addrspace(1) %p2, ptr %a1, align 8
  store ptr addrspace(1) %p2, ptr %b, align 8
  store ptr addrspace(1) %p1, ptr %b1, align 8
  %pa = getelementptr inbounds [2 x ptr addrspace(1)], ptr %a, i64 0, i64 %k
  %pb = getelementptr inbounds [2 x ptr addrspace(1)], ptr %b, i64 0, i64 %k
  %bit = and i32 %tid, 2
  %c = icmp ne i32 %bit, 0
  %q = select i1 %c, ptr %pb, ptr %pa
  %p = load ptr addrspace(1), ptr %q, align 8
  %v = load i32, ptr addrspace(1) %p, align 4
  %po = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %t
  store i32 %v, ptr addrspace(1) %po, align 4
  ret void
}

define void @alloca_select_tg(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
  %a = alloca [4 x i32], align 4
  %x = load i32, ptr addrspace(1) %in, align 4
  %t = zext i32 %tid to i64
  %k = and i64 %t, 3
  %pa = getelementptr inbounds [4 x i32], ptr %a, i64 0, i64 %k
  store i32 %x, ptr %pa, align 4
  %bit = and i32 %tid, 1
  %odd = icmp ne i32 %bit, 0
  %p = select i1 %odd, ptr addrspacecast (ptr addrspace(3) @tg to ptr), ptr %pa
  store i32 %tid, ptr %p, align 4
  %v = load i32, ptr %pa, align 4
  %po = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %t
  store i32 %v, ptr addrspace(1) %po, align 4
  ret void
}

define void @alloca_phi_tg(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
entry:
  %a = alloca [4 x i32], align 4
  %x = load i32, ptr addrspace(1) %in, align 4
  %t = zext i32 %tid to i64
  %k = and i64 %t, 3
  %pa = getelementptr inbounds [4 x i32], ptr %a, i64 0, i64 %k
  store i32 %x, ptr %pa, align 4
  %po = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %t
  %bit = and i32 %tid, 1
  %odd = icmp ne i32 %bit, 0
  br i1 %odd, label %left, label %join

left:
  %t64 = add i64 %t, 64
  %pm = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %t64
  store i32 %tid, ptr addrspace(1) %pm, align 4
  br label %join

join:
  %p = phi ptr [ addrspacecast (ptr addrspace(3) @tg to ptr), %left ], [ %pa, %entry ]
  store i32 %tid, ptr %p, align 4
  %v = load i32, ptr %pa, align 4
  store i32 %v, ptr addrspace(1) %po, align 4
  ret void
}

define void @alloca_ptrs_late(ptr addrspace(1) %in, ptr addrspace(1) %out, ptr addrspace(1) %in2, i32 %tid) {
  %a = alloca [2 x ptr addrspace(1)], align 8
  %b = alloca [2 x ptr addrspace(1)], align 8
  %t = zext i32 %tid to i64
  %k = and i64 %t, 1
  %p1 = getelementptr inbounds i32, ptr addrspace(1) %in, i64 %t
  %p2 = getelementptr inbounds i32, ptr addrspace(1) %in2, i64 %t
  %a1 = getelementptr inbounds [2 x ptr addrspace(1)], ptr %a, i64 0, i64 1
  %b1 = getelementptr inbounds [2 x ptr addrspace(1)], ptr %b, i64 0, i64 1
  store ptr addrspace(1) %in, ptr %a, align 8
  store ptr addrspace(1) %p1, ptr %a1, align 8
  %pa = getelementptr inbounds [2 x ptr addrspace(1)], ptr %a, i64 0, i64 %k
  %pb = getelementptr inbounds [2 x ptr addrspace(1)], ptr %b, i64 0, i64 %k
  %e = load ptr addrspace(1), ptr %pa, align 8
  %ev = load i32, ptr addrspace(1) %e, align 4
  store ptr addrspace(1) %in2, ptr %b, align 8
  store ptr addrspace(1) %p2, ptr %b1, align 8
  %bit = and i32 %tid, 2
  %c = icmp ne i32 %bit, 0
  %q = select i1 %c, ptr %pb, ptr %pa
  %p = load ptr addrspace(1), ptr %q, align 8
  %v = load i32, ptr addrspace(1) %p, align 4
  %r = add i32 %v, %ev
  %po = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %t
  store i32 %r, ptr addrspace(1) %po, align 4
  ret void
}

!air.kernel = !{!0, !1, !2, !3, !4, !5}
!0 = !{ptr @alloca_select, !6, !7}
!1 = !{ptr @alloca_phi, !6, !7}
!2 = !{ptr @alloca_select_ptrs, !6, !8}
!3 = !{ptr @alloca_select_tg, !6, !7}
!4 = !{ptr @alloca_phi_tg, !6, !7}
!5 = !{ptr @alloca_ptrs_late, !6, !8}
!6 = !{}
!7 = !{!9, !10, !12}
!8 = !{!9, !10, !11, !13}
!9 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"in"}
!10 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!11 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"in2"}
!12 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
!13 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
