; Functions that return a struct with a pointer in it, by several `ret`s: Metal's own compiler
; leaves one `ret` a function, so these are written by hand. Every kernel reads `in` (buffer 0) and
; writes a word a thread to `out` (buffer 1). Run by tests/test_air_returned_pointers.py, on
; softpipe, through the V3D's compiler and by this Mac's own GPU; the kernels called refused_* are
; the ones this driver refuses by name, and no GPU is given them.
;
; SPDX-License-Identifier: MIT

source_filename = "returned_pointers"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

%place = type { ptr addrspace(1), i32 }
%pair = type { i32, %place }

; one place, at an offset and with a number that depend on the path
define internal fastcc %place @on_two_paths(ptr addrspace(1) %in, i32 %n) noinline {
entry:
  %odd = trunc i32 %n to i1
  br i1 %odd, label %a, label %b
a:
  %wide = zext i32 %n to i64
  %far = getelementptr inbounds i32, ptr addrspace(1) %in, i64 %wide
  %a0 = insertvalue %place poison, ptr addrspace(1) %far, 0
  %a1 = insertvalue %place %a0, i32 %n, 1
  ret %place %a1
b:
  %b0 = insertvalue %place poison, ptr addrspace(1) %in, 0
  %b1 = insertvalue %place %b0, i32 1000, 1
  ret %place %b1
}

define void @two_returns(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
entry:
  %first = icmp ult i32 %tid, 8
  br i1 %first, label %one, label %two
one:
  %p = call fastcc %place @on_two_paths(ptr addrspace(1) %in, i32 %tid)
  %pp = extractvalue %place %p, 0
  %pn = extractvalue %place %p, 1
  %pw = load i32, ptr addrspace(1) %pp, align 4
  %ps = add i32 %pw, %pn
  br label %done
two:
  %less = sub i32 %tid, 5
  %q = call fastcc %place @on_two_paths(ptr addrspace(1) %in, i32 %less)
  %qp = extractvalue %place %q, 0
  %qn = extractvalue %place %q, 1
  %next = getelementptr inbounds i32, ptr addrspace(1) %qp, i64 1
  %qw = load i32, ptr addrspace(1) %next, align 4
  %qs = xor i32 %qw, %qn
  br label %done
done:
  %sum = phi i32 [ %ps, %one ], [ %qs, %two ]
  %t = zext i32 %tid to i64
  %to = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %t
  store i32 %sum, ptr addrspace(1) %to, align 4
  ret void
}

; the same constant offset on both paths, worked out in each of them
define internal fastcc %place @equal_offsets(ptr addrspace(1) %in, i32 %n) noinline {
entry:
  %odd = trunc i32 %n to i1
  br i1 %odd, label %a, label %b
a:
  %pa = getelementptr inbounds i32, ptr addrspace(1) %in, i64 3
  %a0 = insertvalue %place poison, ptr addrspace(1) %pa, 0
  %a1 = insertvalue %place %a0, i32 1, 1
  ret %place %a1
b:
  %pb = getelementptr inbounds i32, ptr addrspace(1) %in, i64 3
  %b0 = insertvalue %place poison, ptr addrspace(1) %pb, 0
  %b1 = insertvalue %place %b0, i32 2, 1
  ret %place %b1
}

define void @equal_constants(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
  %p = call fastcc %place @equal_offsets(ptr addrspace(1) %in, i32 %tid)
  %pp = extractvalue %place %p, 0
  %pn = extractvalue %place %p, 1
  %w = load i32, ptr addrspace(1) %pp, align 4
  %s = add i32 %w, %pn
  %t = zext i32 %tid to i64
  %to = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %t
  store i32 %s, ptr addrspace(1) %to, align 4
  ret void
}

; a member that one path leaves out, and that is read on the other alone
define internal fastcc %place @half_filled(ptr addrspace(1) %in, i32 %n) noinline {
entry:
  %odd = trunc i32 %n to i1
  br i1 %odd, label %a, label %b
a:
  %wide = zext i32 %n to i64
  %far = getelementptr inbounds i32, ptr addrspace(1) %in, i64 %wide
  %a0 = insertvalue %place poison, ptr addrspace(1) %far, 0
  ret %place %a0
b:
  %b0 = insertvalue %place poison, i32 %n, 1
  ret %place %b0
}

define void @undefined_members(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
entry:
  %p = call fastcc %place @half_filled(ptr addrspace(1) %in, i32 %tid)
  %odd = trunc i32 %tid to i1
  br i1 %odd, label %a, label %b
a:
  %pp = extractvalue %place %p, 0
  %w = load i32, ptr addrspace(1) %pp, align 4
  br label %done
b:
  %pn = extractvalue %place %p, 1
  br label %done
done:
  %sum = phi i32 [ %w, %a ], [ %pn, %b ]
  %t = zext i32 %tid to i64
  %to = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %t
  store i32 %sum, ptr addrspace(1) %to, align 4
  ret void
}

; a struct in a struct, from a function that calls the first two, itself called in a loop
define internal fastcc %pair @nested(ptr addrspace(1) %in, i32 %n) noinline {
  %p = call fastcc %place @on_two_paths(ptr addrspace(1) %in, i32 %n)
  %q = call fastcc %place @equal_offsets(ptr addrspace(1) %in, i32 %n)
  %qp = extractvalue %place %q, 0
  %w = load i32, ptr addrspace(1) %qp, align 4
  %r0 = insertvalue %pair poison, i32 %w, 0
  %r1 = insertvalue %pair %r0, %place %p, 1
  ret %pair %r1
}

define void @in_a_loop(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
entry:
  br label %again
again:
  %i = phi i32 [ 0, %entry ], [ %i1, %again ]
  %sum = phi i32 [ 0, %entry ], [ %sum2, %again ]
  %n = add i32 %i, %tid
  %r = call fastcc %pair @nested(ptr addrspace(1) %in, i32 %n)
  %w = extractvalue %pair %r, 0
  %p = extractvalue %pair %r, 1
  %pp = extractvalue %place %p, 0
  %pn = extractvalue %pair %r, 1, 1
  %v = load i32, ptr addrspace(1) %pp, align 4
  %vw = mul i32 %v, %w
  %sum1 = add i32 %sum, %vw
  %sum2 = xor i32 %sum1, %pn
  %i1 = add i32 %i, 1
  %more = icmp ult i32 %i1, 5
  br i1 %more, label %again, label %done
done:
  %t = zext i32 %tid to i64
  %to = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %t
  store i32 %sum2, ptr addrspace(1) %to, align 4
  ret void
}

define internal fastcc %place @either_buffer(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %n) noinline {
entry:
  %odd = trunc i32 %n to i1
  br i1 %odd, label %a, label %b
a:
  %a0 = insertvalue %place poison, ptr addrspace(1) %in, 0
  ret %place %a0
b:
  %b0 = insertvalue %place poison, ptr addrspace(1) %out, 0
  ret %place %b0
}

define void @refused_places(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
  %p = call fastcc %place @either_buffer(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid)
  %pp = extractvalue %place %p, 0
  store i32 1, ptr addrspace(1) %pp, align 4
  ret void
}

define internal fastcc %place @itself(ptr addrspace(1) %in, i32 %n) noinline {
entry:
  %end = icmp eq i32 %n, 0
  br i1 %end, label %a, label %b
a:
  %a0 = insertvalue %place poison, ptr addrspace(1) %in, 0
  ret %place %a0
b:
  %less = sub i32 %n, 1
  %p = call fastcc %place @itself(ptr addrspace(1) %in, i32 %less)
  ret %place %p
}

define void @refused_recursion(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
  %p = call fastcc %place @itself(ptr addrspace(1) %in, i32 %tid)
  %pp = extractvalue %place %p, 0
  %w = load i32, ptr addrspace(1) %pp, align 4
  store i32 %w, ptr addrspace(1) %out, align 4
  ret void
}

!air.kernel = !{!10, !11, !12, !13, !14, !15}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 9, i32 0}
!2 = !{!"Metal", i32 4, i32 1, i32 0}
!3 = !{}
!4 = !{!5, !6, !7}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"in"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
!10 = !{ptr @two_returns, !3, !4}
!11 = !{ptr @equal_constants, !3, !4}
!12 = !{ptr @undefined_members, !3, !4}
!13 = !{ptr @in_a_loop, !3, !4}
!14 = !{ptr @refused_places, !3, !4}
!15 = !{ptr @refused_recursion, !3, !4}
