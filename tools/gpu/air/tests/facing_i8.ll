; [[front_facing]] taken as an 8-bit integer: the system value is a 1-bit boolean in NIR,
; and widening it to the declared i8 must go through b2i8, not u2u8 -- u2u8 of a boolean
; is invalid NIR and asserts in the V3D compiler (nir_to_vir.c). Found by Project
; Malum's air-unit cases (MIT, commit 94f0eb9, tests/graphics/air-unit/facing_fragment.ll);
; this is a minimal equivalent written for darwin-pi5.
;
; Run: air_metal_test --draw facing_i8.bc facing_i8 125

source_filename = "facing_i8"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-darwin16.5.0"

define <4 x float> @facing_i8(i8 %facing) {
  %front = trunc i8 %facing to i1
  %side = select i1 %front, float 1.0, float -1.0
  %wide = zext i1 %front to i32
  %wf = uitofp i32 %wide to float
  %c0 = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %side, i32 0
  %c1 = insertelement <4 x float> %c0, float %wf, i32 1
  ret <4 x float> %c1
}

!air.fragment = !{!0}
!air.version = !{!1}
!air.language_version = !{!2}
!0 = !{ptr @facing_i8, !3, !6}
!1 = !{i32 2, i32 4, i32 0}
!2 = !{!"Metal", i32 2, i32 4, i32 0}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!6 = !{!7}
!7 = !{i32 0, !"air.front_facing", !"air.arg_type_name", !"bool"}
