; Origin: Pectin, read.ll (commit "main of 2026-12-25")
; SPDX-License-Identifier: MIT
; read() at x 5, y 9, level or sample 2 and layer, face or z 3, as Metal calls it on macOS (_sampler)
; and as it arrives from the iOS simulator, without the read sampler and the offset (_plain).
target triple = "air64_v29-apple-macosx27.2.0"

declare ptr addrspace(2) @air.get_read_sampler()
declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32)
declare { <4 x float>, i8 } @air.read_texture_2d.v4f32.plain(ptr addrspace(1), <2 x i32>, i32, i32, i32)
declare { <4 x half>, i8 } @air.read_texture_2d.i16.v4f16(ptr addrspace(1), ptr addrspace(2), <2 x i16>, <2 x i16>, i16, i32)
declare { <4 x half>, i8 } @air.read_texture_2d.i16.v4f16.plain(ptr addrspace(1), <2 x i16>, i16, i32, i32)
declare { <4 x float>, i8 } @air.read_texture_2d_array.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, i32, <2 x i32>, i32, i32)
declare { <4 x float>, i8 } @air.read_texture_2d_array.v4f32.plain(ptr addrspace(1), <2 x i32>, i32, i32, i32, i32)
declare { <4 x float>, i8 } @air.read_texture_3d.v4f32(ptr addrspace(1), ptr addrspace(2), <3 x i32>, <3 x i32>, i32, i32)
declare { <4 x float>, i8 } @air.read_texture_3d.v4f32.plain(ptr addrspace(1), <3 x i32>, i32, i32, i32)
declare { <4 x float>, i8 } @air.read_texture_cube.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, i32, i32, i32)
declare { <4 x float>, i8 } @air.read_texture_cube.v4f32.plain(ptr addrspace(1), <2 x i32>, i32, i32, i32, i32)
declare { <4 x float>, i8 } @air.read_texture_2d_ms.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, i32, i32)
declare { <4 x float>, i8 } @air.read_texture_2d_ms.v4f32.plain(ptr addrspace(1), <2 x i32>, i32, i32)
declare { float, i8 } @air.read_depth_2d.f32(ptr addrspace(1), ptr addrspace(2), i32, <2 x i32>, <2 x i32>, i32, i32)
declare { float, i8 } @air.read_depth_2d.f32.plain(ptr addrspace(1), i32, <2 x i32>, i32, i32, i32)

define void @read_2d_sampler(ptr addrspace(1) %t, ptr addrspace(1) %out) {
  %s = call ptr addrspace(2) @air.get_read_sampler()
  %r = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x i32> <i32 5, i32 9>, <2 x i32> zeroinitializer, i32 2, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  store <4 x float> %v, ptr addrspace(1) %out, align 16
  ret void
}

define void @read_2d_plain(ptr addrspace(1) %t, ptr addrspace(1) %out) {
  %r = call { <4 x float>, i8 } @air.read_texture_2d.v4f32.plain(ptr addrspace(1) %t, <2 x i32> <i32 5, i32 9>, i32 2, i32 0, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  store <4 x float> %v, ptr addrspace(1) %out, align 16
  ret void
}

define void @read_2d_i16_sampler(ptr addrspace(1) %t, ptr addrspace(1) %out) {
  %s = call ptr addrspace(2) @air.get_read_sampler()
  %r = call { <4 x half>, i8 } @air.read_texture_2d.i16.v4f16(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x i16> <i16 5, i16 9>, <2 x i16> zeroinitializer, i16 2, i32 0)
  %v = extractvalue { <4 x half>, i8 } %r, 0
  store <4 x half> %v, ptr addrspace(1) %out, align 16
  ret void
}

define void @read_2d_i16_plain(ptr addrspace(1) %t, ptr addrspace(1) %out) {
  %r = call { <4 x half>, i8 } @air.read_texture_2d.i16.v4f16.plain(ptr addrspace(1) %t, <2 x i16> <i16 5, i16 9>, i16 2, i32 0, i32 0)
  %v = extractvalue { <4 x half>, i8 } %r, 0
  store <4 x half> %v, ptr addrspace(1) %out, align 16
  ret void
}

define void @read_2d_array_sampler(ptr addrspace(1) %t, ptr addrspace(1) %out) {
  %s = call ptr addrspace(2) @air.get_read_sampler()
  %r = call { <4 x float>, i8 } @air.read_texture_2d_array.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x i32> <i32 5, i32 9>, i32 3, <2 x i32> zeroinitializer, i32 2, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  store <4 x float> %v, ptr addrspace(1) %out, align 16
  ret void
}

define void @read_2d_array_plain(ptr addrspace(1) %t, ptr addrspace(1) %out) {
  %r = call { <4 x float>, i8 } @air.read_texture_2d_array.v4f32.plain(ptr addrspace(1) %t, <2 x i32> <i32 5, i32 9>, i32 3, i32 2, i32 0, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  store <4 x float> %v, ptr addrspace(1) %out, align 16
  ret void
}

define void @read_3d_sampler(ptr addrspace(1) %t, ptr addrspace(1) %out) {
  %s = call ptr addrspace(2) @air.get_read_sampler()
  %r = call { <4 x float>, i8 } @air.read_texture_3d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <3 x i32> <i32 5, i32 9, i32 3>, <3 x i32> zeroinitializer, i32 2, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  store <4 x float> %v, ptr addrspace(1) %out, align 16
  ret void
}

define void @read_3d_plain(ptr addrspace(1) %t, ptr addrspace(1) %out) {
  %r = call { <4 x float>, i8 } @air.read_texture_3d.v4f32.plain(ptr addrspace(1) %t, <3 x i32> <i32 5, i32 9, i32 3>, i32 2, i32 0, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  store <4 x float> %v, ptr addrspace(1) %out, align 16
  ret void
}

define void @read_cube_sampler(ptr addrspace(1) %t, ptr addrspace(1) %out) {
  %s = call ptr addrspace(2) @air.get_read_sampler()
  %r = call { <4 x float>, i8 } @air.read_texture_cube.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x i32> <i32 5, i32 9>, i32 3, i32 2, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  store <4 x float> %v, ptr addrspace(1) %out, align 16
  ret void
}

define void @read_cube_plain(ptr addrspace(1) %t, ptr addrspace(1) %out) {
  %r = call { <4 x float>, i8 } @air.read_texture_cube.v4f32.plain(ptr addrspace(1) %t, <2 x i32> <i32 5, i32 9>, i32 3, i32 2, i32 0, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  store <4 x float> %v, ptr addrspace(1) %out, align 16
  ret void
}

define void @read_2d_ms_sampler(ptr addrspace(1) %t, ptr addrspace(1) %out) {
  %s = call ptr addrspace(2) @air.get_read_sampler()
  %r = call { <4 x float>, i8 } @air.read_texture_2d_ms.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x i32> <i32 5, i32 9>, i32 2, i32 1)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  store <4 x float> %v, ptr addrspace(1) %out, align 16
  ret void
}

define void @read_2d_ms_plain(ptr addrspace(1) %t, ptr addrspace(1) %out) {
  %r = call { <4 x float>, i8 } @air.read_texture_2d_ms.v4f32.plain(ptr addrspace(1) %t, <2 x i32> <i32 5, i32 9>, i32 2, i32 1)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  store <4 x float> %v, ptr addrspace(1) %out, align 16
  ret void
}

define void @read_depth_sampler(ptr addrspace(1) %t, ptr addrspace(1) %out) {
  %s = call ptr addrspace(2) @air.get_read_sampler()
  %r = call { float, i8 } @air.read_depth_2d.f32(ptr addrspace(1) %t, ptr addrspace(2) %s, i32 1, <2 x i32> <i32 5, i32 9>, <2 x i32> zeroinitializer, i32 2, i32 0)
  %v = extractvalue { float, i8 } %r, 0
  store float %v, ptr addrspace(1) %out, align 16
  ret void
}

define void @read_depth_plain(ptr addrspace(1) %t, ptr addrspace(1) %out) {
  %r = call { float, i8 } @air.read_depth_2d.f32.plain(ptr addrspace(1) %t, i32 1, <2 x i32> <i32 5, i32 9>, i32 2, i32 0, i32 0)
  %v = extractvalue { float, i8 } %r, 0
  store float %v, ptr addrspace(1) %out, align 16
  ret void
}

!air.kernel = !{!10, !13, !16, !19, !22, !25, !28, !31, !34, !37, !40, !43, !46, !49}
!0 = !{}
!1 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4"}
!10 = !{ptr @read_2d_sampler, !0, !11}
!11 = !{!12, !1}
!12 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>"}
!13 = !{ptr @read_2d_plain, !0, !14}
!14 = !{!15, !1}
!15 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>"}
!16 = !{ptr @read_2d_i16_sampler, !0, !17}
!17 = !{!18, !1}
!18 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<half, sample>"}
!19 = !{ptr @read_2d_i16_plain, !0, !20}
!20 = !{!21, !1}
!21 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<half, sample>"}
!22 = !{ptr @read_2d_array_sampler, !0, !23}
!23 = !{!24, !1}
!24 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d_array<float, sample>"}
!25 = !{ptr @read_2d_array_plain, !0, !26}
!26 = !{!27, !1}
!27 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d_array<float, sample>"}
!28 = !{ptr @read_3d_sampler, !0, !29}
!29 = !{!30, !1}
!30 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture3d<float, sample>"}
!31 = !{ptr @read_3d_plain, !0, !32}
!32 = !{!33, !1}
!33 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture3d<float, sample>"}
!34 = !{ptr @read_cube_sampler, !0, !35}
!35 = !{!36, !1}
!36 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texturecube<float, sample>"}
!37 = !{ptr @read_cube_plain, !0, !38}
!38 = !{!39, !1}
!39 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texturecube<float, sample>"}
!40 = !{ptr @read_2d_ms_sampler, !0, !41}
!41 = !{!42, !1}
!42 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d_ms<float, read>"}
!43 = !{ptr @read_2d_ms_plain, !0, !44}
!44 = !{!45, !1}
!45 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d_ms<float, read>"}
!46 = !{ptr @read_depth_sampler, !0, !47}
!47 = !{!48, !1}
!48 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"depth2d<float, sample>"}
!49 = !{ptr @read_depth_plain, !0, !50}
!50 = !{!51, !1}
!51 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"depth2d<float, sample>"}
