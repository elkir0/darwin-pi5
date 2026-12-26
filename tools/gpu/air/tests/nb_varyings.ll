; Origin: Project Malum, varyings.ll (commit "main of 2026-12-25")
; SPDX-License-Identifier: MIT
; Every kind of value a vertex function can hand to its fragment function, a bool among them (UTM's display shader).
; The vertex function makes each from the ints of buffer 0. The fragment function turns it back into ints, one target each.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v128:128:128-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

define <{ <4 x float>, i1 }> @bool1_vertex(ptr addrspace(2) %in) {
  %v = load <4 x i32>, ptr addrspace(2) %in, align 16
  %x = extractelement <4 x i32> %v, i32 0
  %y = icmp ne i32 %x, 0
  %s = insertvalue <{ <4 x float>, i1 }> <{ <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, i1 undef }>, i1 %y, 1
  ret <{ <4 x float>, i1 }> %s
}

define <4 x i32> @bool1_fragment(i1 %a) {
  %r = zext i1 %a to i32
  %o = insertelement <4 x i32> zeroinitializer, i32 %r, i32 0
  ret <4 x i32> %o
}

define <{ <4 x float>, <3 x i1> }> @bool3_vertex(ptr addrspace(2) %in) {
  %v = load <4 x i32>, ptr addrspace(2) %in, align 16
  %x = shufflevector <4 x i32> %v, <4 x i32> undef, <3 x i32> <i32 0, i32 1, i32 2>
  %y = icmp ne <3 x i32> %x, zeroinitializer
  %s = insertvalue <{ <4 x float>, <3 x i1> }> <{ <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, <3 x i1> undef }>, <3 x i1> %y, 1
  ret <{ <4 x float>, <3 x i1> }> %s
}

define <4 x i32> @bool3_fragment(<3 x i1> %a) {
  %r = zext <3 x i1> %a to <3 x i32>
  %o = shufflevector <3 x i32> %r, <3 x i32> zeroinitializer, <4 x i32> <i32 0, i32 1, i32 2, i32 3>
  ret <4 x i32> %o
}

define <{ <4 x float>, i8 }> @char1_vertex(ptr addrspace(2) %in) {
  %v = load <4 x i32>, ptr addrspace(2) %in, align 16
  %x = extractelement <4 x i32> %v, i32 0
  %y = trunc i32 %x to i8
  %s = insertvalue <{ <4 x float>, i8 }> <{ <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, i8 undef }>, i8 %y, 1
  ret <{ <4 x float>, i8 }> %s
}

define <4 x i32> @char1_fragment(i8 %a) {
  %r = sext i8 %a to i32
  %o = insertelement <4 x i32> zeroinitializer, i32 %r, i32 0
  ret <4 x i32> %o
}

define <{ <4 x float>, i8 }> @uchar1_vertex(ptr addrspace(2) %in) {
  %v = load <4 x i32>, ptr addrspace(2) %in, align 16
  %x = extractelement <4 x i32> %v, i32 0
  %y = trunc i32 %x to i8
  %s = insertvalue <{ <4 x float>, i8 }> <{ <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, i8 undef }>, i8 %y, 1
  ret <{ <4 x float>, i8 }> %s
}

define <4 x i32> @uchar1_fragment(i8 %a) {
  %r = zext i8 %a to i32
  %o = insertelement <4 x i32> zeroinitializer, i32 %r, i32 0
  ret <4 x i32> %o
}

define <{ <4 x float>, <4 x i8> }> @uchar4_vertex(ptr addrspace(2) %in) {
  %v = load <4 x i32>, ptr addrspace(2) %in, align 16
  %x = bitcast <4 x i32> %v to <4 x i32>
  %y = trunc <4 x i32> %x to <4 x i8>
  %s = insertvalue <{ <4 x float>, <4 x i8> }> <{ <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, <4 x i8> undef }>, <4 x i8> %y, 1
  ret <{ <4 x float>, <4 x i8> }> %s
}

define <4 x i32> @uchar4_fragment(<4 x i8> %a) {
  %r = zext <4 x i8> %a to <4 x i32>
  %o = bitcast <4 x i32> %r to <4 x i32>
  ret <4 x i32> %o
}

define <{ <4 x float>, <2 x i16> }> @short2_vertex(ptr addrspace(2) %in) {
  %v = load <4 x i32>, ptr addrspace(2) %in, align 16
  %x = shufflevector <4 x i32> %v, <4 x i32> undef, <2 x i32> <i32 0, i32 1>
  %y = trunc <2 x i32> %x to <2 x i16>
  %s = insertvalue <{ <4 x float>, <2 x i16> }> <{ <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, <2 x i16> undef }>, <2 x i16> %y, 1
  ret <{ <4 x float>, <2 x i16> }> %s
}

define <4 x i32> @short2_fragment(<2 x i16> %a) {
  %r = sext <2 x i16> %a to <2 x i32>
  %o = shufflevector <2 x i32> %r, <2 x i32> zeroinitializer, <4 x i32> <i32 0, i32 1, i32 2, i32 2>
  ret <4 x i32> %o
}

define <{ <4 x float>, i16 }> @ushort1_vertex(ptr addrspace(2) %in) {
  %v = load <4 x i32>, ptr addrspace(2) %in, align 16
  %x = extractelement <4 x i32> %v, i32 0
  %y = trunc i32 %x to i16
  %s = insertvalue <{ <4 x float>, i16 }> <{ <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, i16 undef }>, i16 %y, 1
  ret <{ <4 x float>, i16 }> %s
}

define <4 x i32> @ushort1_fragment(i16 %a) {
  %r = zext i16 %a to i32
  %o = insertelement <4 x i32> zeroinitializer, i32 %r, i32 0
  ret <4 x i32> %o
}

define <{ <4 x float>, i32 }> @int1_vertex(ptr addrspace(2) %in) {
  %v = load <4 x i32>, ptr addrspace(2) %in, align 16
  %x = extractelement <4 x i32> %v, i32 0
  %s = insertvalue <{ <4 x float>, i32 }> <{ <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, i32 undef }>, i32 %x, 1
  ret <{ <4 x float>, i32 }> %s
}

define <4 x i32> @int1_fragment(i32 %a) {
  %o = insertelement <4 x i32> zeroinitializer, i32 %a, i32 0
  ret <4 x i32> %o
}

define <{ <4 x float>, <3 x i32> }> @uint3_vertex(ptr addrspace(2) %in) {
  %v = load <4 x i32>, ptr addrspace(2) %in, align 16
  %x = shufflevector <4 x i32> %v, <4 x i32> undef, <3 x i32> <i32 0, i32 1, i32 2>
  %s = insertvalue <{ <4 x float>, <3 x i32> }> <{ <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, <3 x i32> undef }>, <3 x i32> %x, 1
  ret <{ <4 x float>, <3 x i32> }> %s
}

define <4 x i32> @uint3_fragment(<3 x i32> %a) {
  %o = shufflevector <3 x i32> %a, <3 x i32> zeroinitializer, <4 x i32> <i32 0, i32 1, i32 2, i32 3>
  ret <4 x i32> %o
}

define <{ <4 x float>, <2 x half> }> @half2_vertex(ptr addrspace(2) %in) {
  %v = load <4 x i32>, ptr addrspace(2) %in, align 16
  %x = shufflevector <4 x i32> %v, <4 x i32> undef, <2 x i32> <i32 0, i32 1>
  %y = sitofp <2 x i32> %x to <2 x half>
  %s = insertvalue <{ <4 x float>, <2 x half> }> <{ <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, <2 x half> undef }>, <2 x half> %y, 1
  ret <{ <4 x float>, <2 x half> }> %s
}

define <4 x i32> @half2_fragment(<2 x half> %a) {
  %r = fptosi <2 x half> %a to <2 x i32>
  %o = shufflevector <2 x i32> %r, <2 x i32> zeroinitializer, <4 x i32> <i32 0, i32 1, i32 2, i32 2>
  ret <4 x i32> %o
}

define <{ <4 x float>, <4 x float> }> @float4_vertex(ptr addrspace(2) %in) {
  %v = load <4 x i32>, ptr addrspace(2) %in, align 16
  %x = bitcast <4 x i32> %v to <4 x i32>
  %y = sitofp <4 x i32> %x to <4 x float>
  %s = insertvalue <{ <4 x float>, <4 x float> }> <{ <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, <4 x float> undef }>, <4 x float> %y, 1
  ret <{ <4 x float>, <4 x float> }> %s
}

define <4 x i32> @float4_fragment(<4 x float> %a) {
  %r = fptosi <4 x float> %a to <4 x i32>
  %o = bitcast <4 x i32> %r to <4 x i32>
  ret <4 x i32> %o
}

!air.vertex = !{!20, !26, !32, !38, !44, !50, !56, !62, !68, !74, !80}
!air.fragment = !{!21, !27, !33, !39, !45, !51, !57, !63, !69, !75, !81}
!10 = !{}
!11 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"int4", !"air.arg_name", !"in"}
!12 = !{!11}
!13 = !{!"air.position", !"air.arg_type_name", !"float4"}
!14 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"int4"}
!15 = !{!14}
!16 = !{!"air.vertex_output", !"user(value)", !"air.arg_type_name", !"bool", !"air.arg_name", !"value"}
!17 = !{!13, !16}
!18 = !{i32 0, !"air.fragment_input", !"user(value)", !"air.flat", !"air.arg_type_name", !"bool", !"air.arg_name", !"value"}
!19 = !{!18}
!20 = !{ptr @bool1_vertex, !17, !12}
!21 = !{ptr @bool1_fragment, !15, !19}
!22 = !{!"air.vertex_output", !"user(value)", !"air.arg_type_name", !"bool3", !"air.arg_name", !"value"}
!23 = !{!13, !22}
!24 = !{i32 0, !"air.fragment_input", !"user(value)", !"air.flat", !"air.arg_type_name", !"bool3", !"air.arg_name", !"value"}
!25 = !{!24}
!26 = !{ptr @bool3_vertex, !23, !12}
!27 = !{ptr @bool3_fragment, !15, !25}
!28 = !{!"air.vertex_output", !"user(value)", !"air.arg_type_name", !"char", !"air.arg_name", !"value"}
!29 = !{!13, !28}
!30 = !{i32 0, !"air.fragment_input", !"user(value)", !"air.flat", !"air.arg_type_name", !"char", !"air.arg_name", !"value"}
!31 = !{!30}
!32 = !{ptr @char1_vertex, !29, !12}
!33 = !{ptr @char1_fragment, !15, !31}
!34 = !{!"air.vertex_output", !"user(value)", !"air.arg_type_name", !"uchar", !"air.arg_name", !"value"}
!35 = !{!13, !34}
!36 = !{i32 0, !"air.fragment_input", !"user(value)", !"air.flat", !"air.arg_type_name", !"uchar", !"air.arg_name", !"value"}
!37 = !{!36}
!38 = !{ptr @uchar1_vertex, !35, !12}
!39 = !{ptr @uchar1_fragment, !15, !37}
!40 = !{!"air.vertex_output", !"user(value)", !"air.arg_type_name", !"uchar4", !"air.arg_name", !"value"}
!41 = !{!13, !40}
!42 = !{i32 0, !"air.fragment_input", !"user(value)", !"air.flat", !"air.arg_type_name", !"uchar4", !"air.arg_name", !"value"}
!43 = !{!42}
!44 = !{ptr @uchar4_vertex, !41, !12}
!45 = !{ptr @uchar4_fragment, !15, !43}
!46 = !{!"air.vertex_output", !"user(value)", !"air.arg_type_name", !"short2", !"air.arg_name", !"value"}
!47 = !{!13, !46}
!48 = !{i32 0, !"air.fragment_input", !"user(value)", !"air.flat", !"air.arg_type_name", !"short2", !"air.arg_name", !"value"}
!49 = !{!48}
!50 = !{ptr @short2_vertex, !47, !12}
!51 = !{ptr @short2_fragment, !15, !49}
!52 = !{!"air.vertex_output", !"user(value)", !"air.arg_type_name", !"ushort", !"air.arg_name", !"value"}
!53 = !{!13, !52}
!54 = !{i32 0, !"air.fragment_input", !"user(value)", !"air.flat", !"air.arg_type_name", !"ushort", !"air.arg_name", !"value"}
!55 = !{!54}
!56 = !{ptr @ushort1_vertex, !53, !12}
!57 = !{ptr @ushort1_fragment, !15, !55}
!58 = !{!"air.vertex_output", !"user(value)", !"air.arg_type_name", !"int", !"air.arg_name", !"value"}
!59 = !{!13, !58}
!60 = !{i32 0, !"air.fragment_input", !"user(value)", !"air.flat", !"air.arg_type_name", !"int", !"air.arg_name", !"value"}
!61 = !{!60}
!62 = !{ptr @int1_vertex, !59, !12}
!63 = !{ptr @int1_fragment, !15, !61}
!64 = !{!"air.vertex_output", !"user(value)", !"air.arg_type_name", !"uint3", !"air.arg_name", !"value"}
!65 = !{!13, !64}
!66 = !{i32 0, !"air.fragment_input", !"user(value)", !"air.flat", !"air.arg_type_name", !"uint3", !"air.arg_name", !"value"}
!67 = !{!66}
!68 = !{ptr @uint3_vertex, !65, !12}
!69 = !{ptr @uint3_fragment, !15, !67}
!70 = !{!"air.vertex_output", !"user(value)", !"air.arg_type_name", !"half2", !"air.arg_name", !"value"}
!71 = !{!13, !70}
!72 = !{i32 0, !"air.fragment_input", !"user(value)", !"air.center", !"air.perspective", !"air.arg_type_name", !"half2", !"air.arg_name", !"value"}
!73 = !{!72}
!74 = !{ptr @half2_vertex, !71, !12}
!75 = !{ptr @half2_fragment, !15, !73}
!76 = !{!"air.vertex_output", !"user(value)", !"air.arg_type_name", !"float4", !"air.arg_name", !"value"}
!77 = !{!13, !76}
!78 = !{i32 0, !"air.fragment_input", !"user(value)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"value"}
!79 = !{!78}
!80 = !{ptr @float4_vertex, !77, !12}
!81 = !{ptr @float4_fragment, !15, !79}
