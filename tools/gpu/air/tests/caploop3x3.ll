; A fragment shader whose only loops have a constant trip count: a 3x3 nested loop of
; texture samples, like the shadow filter of Apple's Chess fsChess. What
; `xcrun --sdk macosx metal -S -emit-llvm` writes for:
;
;     fragment half4 caploop3x3(texture2d<half> image [[texture(0)]],
;                               sampler linear [[sampler(0)]]) {
;         half4 sum = half4(0);
;         for (int i = -1; i <= 1; i++)
;             for (int j = -1; j <= 1; j++)
;                 sum += image.sample(linear, float2(i, j) * 0.01h);
;         return sum * (1.0h / 9.0h); }
;
; Drawn by v3d-dryrun beside caploop_vs.ll (tests/test_air_loop_cap.py): with the
; iteration cap on every loop the V3D shader-db line counts the loops; when
; air_cap_loops skips the loops Mesa's loop analysis proves bounded, they unroll.
;
; SPDX-License-Identifier: MIT
; ModuleID = 'caploop3x3.metal'
source_filename = "caploop3x3.metal"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

%struct._texture_2d_t = type opaque
%struct._sampler_t = type opaque

; Function Attrs: convergent mustprogress nofree nounwind readonly willreturn
define <4 x half> @caploop3x3(%struct._texture_2d_t addrspace(1)* %0, %struct._sampler_t addrspace(2)* nocapture readonly %1) local_unnamed_addr #0 {
  br label %3

3:                                                ; preds = %2, %10
  %4 = phi <4 x half> [ zeroinitializer, %2 ], [ %21, %10 ]
  %5 = phi i32 [ -1, %2 ], [ %11, %10 ]
  %6 = tail call fast float @air.convert.f.f32.s.i32(i32 %5) #3
  %7 = insertelement <2 x float> undef, float %6, i64 0
  br label %13

8:                                                ; preds = %10
  %9 = fmul fast <4 x half> %21, <half 0xH2F1C, half 0xH2F1C, half 0xH2F1C, half 0xH2F1C>
  ret <4 x half> %9

10:                                               ; preds = %13
  %11 = add nsw i32 %5, 1
  %12 = icmp eq i32 %11, 2
  br i1 %12, label %8, label %3, !llvm.loop !22

13:                                               ; preds = %3, %13
  %14 = phi <4 x half> [ %4, %3 ], [ %21, %13 ]
  %15 = phi i32 [ -1, %3 ], [ %22, %13 ]
  %16 = tail call fast float @air.convert.f.f32.s.i32(i32 %15) #3
  %17 = insertelement <2 x float> %7, float %16, i64 1
  %18 = fmul fast <2 x float> %17, <float 0x3F847C0000000000, float 0x3F847C0000000000>
  %19 = tail call { <4 x half>, i8 } @air.sample_texture_2d.v4f16(%struct._texture_2d_t addrspace(1)* nocapture readonly %0, %struct._sampler_t addrspace(2)* nocapture readonly %1, <2 x float> %18, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0) #4, !alias.scope !24
  %20 = extractvalue { <4 x half>, i8 } %19, 0
  %21 = fadd fast <4 x half> %20, %14
  %22 = add nsw i32 %15, 1
  %23 = icmp eq i32 %22, 2
  br i1 %23, label %10, label %13, !llvm.loop !28
}

; Function Attrs: mustprogress nofree nosync nounwind readnone willreturn
declare float @air.convert.f.f32.s.i32(i32) local_unnamed_addr #1

; Function Attrs: argmemonly convergent mustprogress nofree nounwind readonly willreturn
declare { <4 x half>, i8 } @air.sample_texture_2d.v4f16(%struct._texture_2d_t addrspace(1)* nocapture readonly, %struct._sampler_t addrspace(2)* nocapture readonly, <2 x float>, i1, <2 x i32>, i1, float, float, i32) local_unnamed_addr #2

attributes #0 = { convergent mustprogress nofree nounwind readonly willreturn "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="64" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }
attributes #1 = { mustprogress nofree nosync nounwind readnone willreturn }
attributes #2 = { argmemonly convergent mustprogress nofree nounwind readonly willreturn }
attributes #3 = { nounwind readnone willreturn }
attributes #4 = { argmemonly convergent nounwind readonly willreturn }

!llvm.module.flags = !{!0, !1, !2, !3, !4, !5, !6, !7, !8}
!air.fragment = !{!9}
!air.compile_options = !{!15, !16, !17}
!llvm.ident = !{!18}
!air.version = !{!19}
!air.language_version = !{!20}
!air.source_file_name = !{!21}

!0 = !{i32 2, !"SDK Version", [2 x i32] [i32 27, i32 2]}
!1 = !{i32 1, !"wchar_size", i32 4}
!2 = !{i32 7, !"frame-pointer", i32 2}
!3 = !{i32 7, !"air.max_device_buffers", i32 31}
!4 = !{i32 7, !"air.max_constant_buffers", i32 31}
!5 = !{i32 7, !"air.max_threadgroup_buffers", i32 31}
!6 = !{i32 7, !"air.max_textures", i32 128}
!7 = !{i32 7, !"air.max_read_write_textures", i32 8}
!8 = !{i32 7, !"air.max_samplers", i32 16}
!9 = !{<4 x half> (%struct._texture_2d_t addrspace(1)*, %struct._sampler_t addrspace(2)*)* @caploop3x3, !10, !12}
!10 = !{!11}
!11 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4"}
!12 = !{!13, !14}
!13 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<half, sample>", !"air.arg_name", !"image"}
!14 = !{i32 1, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"linear"}
!15 = !{!"air.compile.denorms_disable"}
!16 = !{!"air.compile.fast_math_enable"}
!17 = !{!"air.compile.framebuffer_fetch_enable"}
!18 = !{!"Apple metal version 32023.922 (metalfe-32023.922.4)"}
!19 = !{i32 2, i32 9, i32 0}
!20 = !{!"Metal", i32 4, i32 1, i32 0}
!21 = !{!"caploop3x3.metal"}
!22 = distinct !{!22, !23}
!23 = !{!"llvm.loop.mustprogress"}
!24 = !{!25, !27}
!25 = distinct !{!25, !26, !"air-alias-scope-textures"}
!26 = distinct !{!26, !"air-alias-scopes(caploop3x3)"}
!27 = distinct !{!27, !26, !"air-alias-scope-samplers"}
!28 = distinct !{!28, !23}
