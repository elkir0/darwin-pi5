; The vertex half of the loop-cap fixtures: a quad from the vertex number alone, no
; buffer, so the draw binds nothing the fragment does not want. What
; `xcrun --sdk macosx metal -S -emit-llvm` writes for:
;
;     struct Corner { float4 position [[position]]; };
;     vertex Corner caploop_vs(uint vid [[vertex_id]]) {
;         float2 c = float2(vid & 1, (vid >> 1) & 1);
;         return {float4(c * 2.0 - 1.0, 0.0, 1.0)}; }
;
; Packed with caploop3x3.ll or caploopbuf.ll into one .metallib and drawn by
; v3d-dryrun (tests/test_air_loop_cap.py packs the modules: a bare module is one entry
; point, and a draw needs two).
;
; SPDX-License-Identifier: MIT
; ModuleID = 'caploop_vs.metal'
source_filename = "caploop_vs.metal"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

; Function Attrs: mustprogress nofree nosync nounwind readnone willreturn
define <{ <4 x float> }> @caploop_vs(i32 noundef %0) local_unnamed_addr #0 {
  %2 = and i32 %0, 1
  %3 = tail call fast float @air.convert.f.f32.u.i32(i32 %2) #2
  %4 = insertelement <2 x float> undef, float %3, i64 0
  %5 = lshr i32 %0, 1
  %6 = and i32 %5, 1
  %7 = tail call fast float @air.convert.f.f32.u.i32(i32 %6) #2
  %8 = insertelement <2 x float> %4, float %7, i64 1
  %9 = fmul fast <2 x float> %8, <float 2.000000e+00, float 2.000000e+00>
  %10 = fadd fast <2 x float> %9, <float -1.000000e+00, float -1.000000e+00>
  %11 = shufflevector <2 x float> %10, <2 x float> poison, <4 x i32> <i32 0, i32 1, i32 undef, i32 undef>
  %12 = shufflevector <4 x float> %11, <4 x float> <float poison, float poison, float 0.000000e+00, float 1.000000e+00>, <4 x i32> <i32 0, i32 1, i32 6, i32 7>
  %13 = insertvalue <{ <4 x float> }> undef, <4 x float> %12, 0
  ret <{ <4 x float> }> %13
}

; Function Attrs: mustprogress nofree nosync nounwind readnone willreturn
declare float @air.convert.f.f32.u.i32(i32) local_unnamed_addr #1

attributes #0 = { mustprogress nofree nosync nounwind readnone willreturn "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="0" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }
attributes #1 = { mustprogress nofree nosync nounwind readnone willreturn }
attributes #2 = { nounwind readnone willreturn }

!llvm.module.flags = !{!0, !1, !2, !3, !4, !5, !6, !7, !8}
!air.vertex = !{!9}
!air.compile_options = !{!14, !15, !16}
!llvm.ident = !{!17}
!air.version = !{!18}
!air.language_version = !{!19}
!air.source_file_name = !{!20}

!0 = !{i32 2, !"SDK Version", [2 x i32] [i32 27, i32 2]}
!1 = !{i32 1, !"wchar_size", i32 4}
!2 = !{i32 7, !"frame-pointer", i32 2}
!3 = !{i32 7, !"air.max_device_buffers", i32 31}
!4 = !{i32 7, !"air.max_constant_buffers", i32 31}
!5 = !{i32 7, !"air.max_threadgroup_buffers", i32 31}
!6 = !{i32 7, !"air.max_textures", i32 128}
!7 = !{i32 7, !"air.max_read_write_textures", i32 8}
!8 = !{i32 7, !"air.max_samplers", i32 16}
!9 = !{<{ <4 x float> }> (i32)* @caploop_vs, !10, !12}
!10 = !{!11}
!11 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!12 = !{!13}
!13 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!14 = !{!"air.compile.denorms_disable"}
!15 = !{!"air.compile.fast_math_enable"}
!16 = !{!"air.compile.framebuffer_fetch_enable"}
!17 = !{!"Apple metal version 32023.922 (metalfe-32023.922.4)"}
!18 = !{i32 2, i32 9, i32 0}
!19 = !{!"Metal", i32 4, i32 1, i32 0}
!20 = !{!"caploop_vs.metal"}
