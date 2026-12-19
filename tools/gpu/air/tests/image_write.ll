; SPDX-License-Identifier: MIT
; Copyright (c) 2026 DarwinTV contributors
;
; Minimal compute kernel writing a constant float4 to a write-only texture2d at
; slot 0, one texel per thread. Drives air_metal_test --dispatch-image on
; softpipe without Apple binaries: the store names no pixel format, as Metal's
; texture2d<float, access::write> does not, so RWA_FORMAT_IMAGES decides
; whether the library gives it the bound texture's.
;
;     kernel void image_write(texture2d<float, access::write> dest [[texture(0)]],
;                             uint2 gid [[thread_position_in_grid]]) {
;         dest.write(float4(0.25, 0.5, 0.75, 1.0), gid); }

source_filename = "image_write"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-darwin16.5.0"

declare void @air.write_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, <4 x float>, i32, i32) local_unnamed_addr

define void @image_write(ptr addrspace(1) %0, <2 x i32> %gid) local_unnamed_addr {
  tail call void @air.write_texture_2d.v4f32(ptr addrspace(1) %0, <2 x i32> %gid, <4 x float> <float 2.500000e-01, float 5.000000e-01, float 7.500000e-01, float 1.000000e+00>, i32 0, i32 2)
  ret void
}

!air.kernel = !{!3}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @image_write, !4, !5}
!4 = !{}
!5 = !{!6, !7}
!6 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, write>", !"air.arg_name", !"dest"}
!7 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
