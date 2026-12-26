; Origin: Project Malum, indirect.ll (commit "main of 2026-12-25")
; SPDX-License-Identifier: MIT
; Buffers reached through an argument buffer, as ANGLE's shaders read WebGL 2 uniform blocks:
;   struct Blocks {
;       constant Transform *transform [[id(1)]];
;       constant Block *one [[id(3)]];
;       array<constant Block *, 2> many [[id(4)]];
;   };
; at [[buffer(24)]]. The ids have gaps, so an id is not the pointer's place in the structure.
; @indirect_dynamic chooses a member of 'many' at run time, @indirect_value reads the pointer's bits.
; @samples_fragment writes get_num_samples() as its colour.
; Textures in an argument buffer, as MoltenVK hands over a descriptor set (Minecraft's clouds):
;   struct Set {
;       constant float4 *block [[id(0)]];
;       texture_buffer<int> faces [[id(2)]];
;       array<texture2d<float>, 2> pictures [[id(5)]];
;       sampler smp [[id(9)]];
;   };
; at [[buffer(3)]]. @texture_fragment also has a texture of its own at [[texture(15)]].
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v128:128:128-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

%block = type { <4 x float> }
%transform = type { <4 x float>, <4 x float> }
%array = type { [2 x ptr addrspace(2)] }
%set = type { ptr addrspace(2), ptr addrspace(1), [2 x ptr addrspace(1)], ptr addrspace(2) }
%blocks = type { ptr addrspace(2), ptr addrspace(2), %array }

define <4 x float> @indirect_vertex(ptr addrspace(2) %b, <4 x float> %p) {
  %at = getelementptr inbounds %blocks, ptr addrspace(2) %b, i64 0, i32 0
  %t = load ptr addrspace(2), ptr addrspace(2) %at, align 8
  %scale = load <4 x float>, ptr addrspace(2) %t, align 16
  %oat = getelementptr inbounds %transform, ptr addrspace(2) %t, i64 0, i32 1
  %offset = load <4 x float>, ptr addrspace(2) %oat, align 16
  %s = fmul <4 x float> %p, %scale
  %r = fadd <4 x float> %s, %offset
  ret <4 x float> %r
}

define <4 x float> @indirect_fragment(ptr addrspace(2) %b, ptr addrspace(2) %k) {
  %at1 = getelementptr inbounds %blocks, ptr addrspace(2) %b, i64 0, i32 1
  %one = load ptr addrspace(2), ptr addrspace(2) %at1, align 8
  %c1 = load <4 x float>, ptr addrspace(2) %one, align 16
  %at2 = getelementptr inbounds %blocks, ptr addrspace(2) %b, i64 0, i32 2, i32 0, i64 1
  %two = load ptr addrspace(2), ptr addrspace(2) %at2, align 8
  %c2 = load <4 x float>, ptr addrspace(2) %two, align 16
  %again = load ptr addrspace(2), ptr addrspace(2) %at1, align 8
  %c3 = load <4 x float>, ptr addrspace(2) %again, align 16
  %f = load <4 x float>, ptr addrspace(2) %k, align 16
  %m = fmul <4 x float> %c2, %f
  %s = fadd <4 x float> %m, %c1
  %r = fadd <4 x float> %s, %c3
  ret <4 x float> %r
}

define <4 x float> @indirect_dynamic(ptr addrspace(2) %b, ptr addrspace(2) %k) {
  %i = load i32, ptr addrspace(2) %k, align 4
  %w = zext i32 %i to i64
  %at = getelementptr inbounds %blocks, ptr addrspace(2) %b, i64 0, i32 2, i32 0, i64 %w
  %p = load ptr addrspace(2), ptr addrspace(2) %at, align 8
  %c = load <4 x float>, ptr addrspace(2) %p, align 16
  ret <4 x float> %c
}

define <4 x float> @indirect_value(ptr addrspace(2) %b, ptr addrspace(2) %k) {
  %v = load <4 x float>, ptr addrspace(2) %b, align 16
  ret <4 x float> %v
}

define <4 x float> @samples_fragment() {
  %n = call i32 @air.get_num_samples.i32(i32 0)
  %f = call float @air.convert.f.f32.u.i32(i32 %n)
  %v = insertelement <4 x float> zeroinitializer, float %f, i64 0
  ret <4 x float> %v
}

define <4 x float> @texture_vertex(ptr addrspace(2) %b, <4 x float> %p) {
  %bat = getelementptr inbounds %set, ptr addrspace(2) %b, i64 0, i32 0
  %block = load ptr addrspace(2), ptr addrspace(2) %bat, align 8
  %base = load <4 x float>, ptr addrspace(2) %block, align 16
  %fat = getelementptr inbounds %set, ptr addrspace(2) %b, i64 0, i32 1
  %faces = load ptr addrspace(1), ptr addrspace(2) %fat, align 8
  %r = call { <4 x i32>, i8 } @air.read_texture_buffer_1d.s.v4i32(ptr addrspace(1) %faces, i32 7, i32 0, i32 1)
  %v = extractvalue { <4 x i32>, i8 } %r, 0
  %f = call <4 x float> @air.convert.f.v4f32.s.v4i32(<4 x i32> %v)
  %s = fadd <4 x float> %p, %base
  %o = fadd <4 x float> %s, %f
  ret <4 x float> %o
}

define <4 x float> @texture_fragment(ptr addrspace(2) %b, ptr addrspace(1) %own) {
  %at0 = getelementptr inbounds %set, ptr addrspace(2) %b, i64 0, i32 2, i64 0
  %t0 = load ptr addrspace(1), ptr addrspace(2) %at0, align 8
  %at1 = getelementptr inbounds %set, ptr addrspace(2) %b, i64 0, i32 2, i64 1
  %t1 = load ptr addrspace(1), ptr addrspace(2) %at1, align 8
  %again = load ptr addrspace(1), ptr addrspace(2) %at0, align 8
  %r0 = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %t0, <2 x i32> zeroinitializer, i32 0, i32 0, i32 1)
  %r1 = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %t1, <2 x i32> zeroinitializer, i32 0, i32 0, i32 1)
  %r2 = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %again, <2 x i32> <i32 1, i32 1>, i32 0, i32 0, i32 1)
  %r3 = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %own, <2 x i32> zeroinitializer, i32 0, i32 0, i32 1)
  %c0 = extractvalue { <4 x float>, i8 } %r0, 0
  %c1 = extractvalue { <4 x float>, i8 } %r1, 0
  %c2 = extractvalue { <4 x float>, i8 } %r2, 0
  %c3 = extractvalue { <4 x float>, i8 } %r3, 0
  %s1 = fadd <4 x float> %c0, %c1
  %s2 = fadd <4 x float> %c2, %c3
  %s = fadd <4 x float> %s1, %s2
  ret <4 x float> %s
}

define <4 x float> @sampler_fragment(ptr addrspace(2) %b, ptr addrspace(1) %own) {
  %at = getelementptr inbounds %set, ptr addrspace(2) %b, i64 0, i32 3
  %smp = load ptr addrspace(2), ptr addrspace(2) %at, align 8
  %r = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %own, ptr addrspace(2) %smp, <2 x float> zeroinitializer, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %c = extractvalue { <4 x float>, i8 } %r, 0
  ret <4 x float> %c
}

declare { <4 x i32>, i8 } @air.read_texture_buffer_1d.s.v4i32(ptr addrspace(1), i32, i32, i32)
declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, i32, i32, i32)
declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)
declare <4 x float> @air.convert.f.v4f32.s.v4i32(<4 x i32>)
declare i32 @air.get_num_samples.i32(i32)
declare float @air.convert.f.f32.u.i32(i32)

!air.vertex = !{!0, !30}
!air.fragment = !{!10, !11, !12, !13, !31, !32}

!30 = !{ptr @texture_vertex, !1, !33}
!31 = !{ptr @texture_fragment, !14, !34}
!32 = !{ptr @sampler_fragment, !14, !34}
!33 = !{!35, !4}
!34 = !{!35, !36}
!35 = !{i32 0, !"air.indirect_buffer", !"air.buffer_size", i32 40, !"air.location_index", i32 3, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !37, !"air.arg_type_size", i32 40, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"Set", !"air.arg_name", !"s"}
!36 = !{i32 1, !"air.texture", !"air.location_index", i32 15, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"own"}
!37 = !{i32 0, i32 8, i32 0, !"float4", !"block", !"air.indirect_argument", !38, i32 8, i32 8, i32 0, !"texture_buffer<int, read>", !"faces", !"air.indirect_argument", !39, !"air.struct_type_info", !40, i32 16, i32 16, i32 0, !"metal::array", !"pictures", !"air.indirect_argument", i32 5, i32 32, i32 8, i32 0, !"sampler", !"smp", !"air.indirect_argument", !42}
!38 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"float4", !"air.arg_name", !"block"}
!39 = !{i32 1, !"air.texture", !"air.location_index", i32 2, i32 1, !"air.read", !"air.arg_type_name", !"texture_buffer<int, read>", !"air.arg_name", !"faces"}
!40 = !{i32 0, i32 8, i32 2, !"texture2d<float, sample>", !"__elems", !"air.indirect_argument", !41}
!41 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"__elems"}
!42 = !{i32 3, !"air.sampler", !"air.location_index", i32 9, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"smp"}

!0 = !{ptr @indirect_vertex, !1, !2}
!1 = !{!3}
!2 = !{!20, !4}
!3 = !{!"air.position", !"air.arg_type_name", !"float4"}
!4 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}

!10 = !{ptr @indirect_fragment, !14, !15}
!11 = !{ptr @indirect_dynamic, !14, !15}
!12 = !{ptr @indirect_value, !14, !15}
!13 = !{ptr @samples_fragment, !14, !16}
!14 = !{!17}
!15 = !{!20, !18}
!16 = !{}
!17 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!18 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 17, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"k"}

!20 = !{i32 0, !"air.indirect_buffer", !"air.buffer_size", i32 32, !"air.location_index", i32 24, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !21, !"air.arg_type_size", i32 32, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"Blocks", !"air.arg_name", !"b"}
!21 = !{i32 0, i32 8, i32 0, !"Transform", !"transform", !"air.indirect_argument", !22, i32 8, i32 8, i32 0, !"Block", !"one", !"air.indirect_argument", !23, !"air.struct_type_info", !24, i32 16, i32 16, i32 0, !"metal::array", !"many", !"air.indirect_argument", i32 4}
!22 = !{i32 0, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"Transform", !"air.arg_name", !"transform"}
!23 = !{i32 1, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"Block", !"air.arg_name", !"one"}
!24 = !{i32 0, i32 8, i32 2, !"Block", !"__elems", !"air.indirect_argument", !25}
!25 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"Block", !"air.arg_name", !"__elems"}
