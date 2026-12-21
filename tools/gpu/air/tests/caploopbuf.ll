; A fragment shader whose loop trip count is read from a buffer, the case the iteration
; cap exists for. What `xcrun --sdk macosx metal -S -emit-llvm` writes for:
;
;     fragment half4 caploopbuf(device const uint *counts [[buffer(0)]],
;                               texture2d<half> image [[texture(0)]],
;                               sampler linear [[sampler(0)]]) {
;         half4 sum = half4(0);
;         for (uint i = 0; i < counts[0]; i++)
;             sum += image.sample(linear, float2(i) * 0.01h);
;         return sum; }
;
; Drawn by v3d-dryrun beside caploop_vs.ll (tests/test_air_loop_cap.py): the loop must
; keep its cap whether or not air_cap_loops skips provably bounded loops.
;
; SPDX-License-Identifier: MIT
; ModuleID = 'caploopbuf.metal'
source_filename = "caploopbuf.metal"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

%struct._texture_2d_t = type opaque
%struct._sampler_t = type opaque

; Function Attrs: convergent mustprogress nofree nounwind readonly willreturn
define <4 x half> @caploopbuf(i32 addrspace(1)* nocapture noundef readonly "air-buffer-no-alias" %0, %struct._texture_2d_t addrspace(1)* %1, %struct._sampler_t addrspace(2)* nocapture readonly %2) local_unnamed_addr #0 {
  %4 = load i32, i32 addrspace(1)* %0, align 4, !tbaa !23, !alias.scope !27, !noalias !30
  %5 = icmp eq i32 %4, 0
  br i1 %5, label %6, label %8

6:                                                ; preds = %8, %3
  %7 = phi <4 x half> [ zeroinitializer, %3 ], [ %17, %8 ]
  ret <4 x half> %7

8:                                                ; preds = %3, %8
  %9 = phi <4 x half> [ %17, %8 ], [ zeroinitializer, %3 ]
  %10 = phi i32 [ %18, %8 ], [ 0, %3 ]
  %11 = tail call fast float @air.convert.f.f32.u.i32(i32 %10) #3
  %12 = insertelement <2 x float> poison, float %11, i64 0
  %13 = fmul fast <2 x float> %12, <float 0x3F847C0000000000, float poison>
  %14 = shufflevector <2 x float> %13, <2 x float> poison, <2 x i32> zeroinitializer
  %15 = tail call { <4 x half>, i8 } @air.sample_texture_2d.v4f16(%struct._texture_2d_t addrspace(1)* nocapture readonly %1, %struct._sampler_t addrspace(2)* nocapture readonly %2, <2 x float> %14, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0) #4, !alias.scope !30, !noalias !27
  %16 = extractvalue { <4 x half>, i8 } %15, 0
  %17 = fadd fast <4 x half> %16, %9
  %18 = add nuw i32 %10, 1
  %19 = icmp eq i32 %18, %4
  br i1 %19, label %6, label %8, !llvm.loop !33
}

; Function Attrs: mustprogress nofree nosync nounwind readnone willreturn
declare float @air.convert.f.f32.u.i32(i32) local_unnamed_addr #1

; Function Attrs: argmemonly convergent mustprogress nofree nounwind readonly willreturn
declare { <4 x half>, i8 } @air.sample_texture_2d.v4f16(%struct._texture_2d_t addrspace(1)* nocapture readonly, %struct._sampler_t addrspace(2)* nocapture readonly, <2 x float>, i1, <2 x i32>, i1, float, float, i32) local_unnamed_addr #2

attributes #0 = { convergent mustprogress nofree nounwind readonly willreturn "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="64" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }
attributes #1 = { mustprogress nofree nosync nounwind readnone willreturn }
attributes #2 = { argmemonly convergent mustprogress nofree nounwind readonly willreturn }
attributes #3 = { nounwind readnone willreturn }
attributes #4 = { argmemonly convergent nounwind readonly willreturn }

!llvm.module.flags = !{!0, !1, !2, !3, !4, !5, !6, !7, !8}
!air.fragment = !{!9}
!air.compile_options = !{!16, !17, !18}
!llvm.ident = !{!19}
!air.version = !{!20}
!air.language_version = !{!21}
!air.source_file_name = !{!22}

!0 = !{i32 2, !"SDK Version", [2 x i32] [i32 27, i32 2]}
!1 = !{i32 1, !"wchar_size", i32 4}
!2 = !{i32 7, !"frame-pointer", i32 2}
!3 = !{i32 7, !"air.max_device_buffers", i32 31}
!4 = !{i32 7, !"air.max_constant_buffers", i32 31}
!5 = !{i32 7, !"air.max_threadgroup_buffers", i32 31}
!6 = !{i32 7, !"air.max_textures", i32 128}
!7 = !{i32 7, !"air.max_read_write_textures", i32 8}
!8 = !{i32 7, !"air.max_samplers", i32 16}
!9 = !{<4 x half> (i32 addrspace(1)*, %struct._texture_2d_t addrspace(1)*, %struct._sampler_t addrspace(2)*)* @caploopbuf, !10, !12}
!10 = !{!11}
!11 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4"}
!12 = !{!13, !14, !15}
!13 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"counts"}
!14 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<half, sample>", !"air.arg_name", !"image"}
!15 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"linear"}
!16 = !{!"air.compile.denorms_disable"}
!17 = !{!"air.compile.fast_math_enable"}
!18 = !{!"air.compile.framebuffer_fetch_enable"}
!19 = !{!"Apple metal version 32023.922 (metalfe-32023.922.4)"}
!20 = !{i32 2, i32 9, i32 0}
!21 = !{!"Metal", i32 4, i32 1, i32 0}
!22 = !{!"caploopbuf.metal"}
!23 = !{!24, !24, i64 0}
!24 = !{!"int", !25, i64 0}
!25 = !{!"omnipotent char", !26, i64 0}
!26 = !{!"Simple C++ TBAA"}
!27 = !{!28}
!28 = distinct !{!28, !29, !"air-alias-scope-arg(0)"}
!29 = distinct !{!29, !"air-alias-scopes(caploopbuf)"}
!30 = !{!31, !32}
!31 = distinct !{!31, !29, !"air-alias-scope-textures"}
!32 = distinct !{!32, !29, !"air-alias-scope-samplers"}
!33 = distinct !{!33, !34}
!34 = !{!"llvm.loop.mustprogress"}
