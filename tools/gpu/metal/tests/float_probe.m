/*
 * float_probe.m — what the GPU answers for NaN, infinities, zeros and tiny numbers (tools/gpu/metal/README.md), on
 * the model of msaa_probe.m. Built by scripts/build-metal-macos.sh as <dir>/float-probe; runs against whatever device
 * MTLCreateSystemDefaultDevice answers (DtvMetalDevice on the board, Apple's GPU on a Mac). One table of entries,
 * each computed four ways — a compute kernel writing a buffer and a fragment shader writing an RGBA32Float target
 * (a full-screen triangle, one pixel an entry), each compiled once with fast math and once without (MTLCompileOptions
 * mathMode, or fastMathEnabled where the SDK has none) — and again in half (inputs and arithmetic in half, the result
 * converted to float): eight columns a line, cf cs ff fs, then the half four. The inputs come from a buffer, never
 * from constants in the shader, so nothing is folded. Then the targets: a fragment returning NaN, +inf, -1, 2 into
 * RGBA16Float, RG16Float and RGBA8Unorm without blending, and an opaque colour with source-over (One,
 * OneMinusSourceAlpha) and with (One, Zero) blending over targets cleared to NaN and to +inf (does 0 x NaN stay
 * NaN?), the read-back values. Output: "float: NAME | expect E | cf=V cs=V ff=V fs=V | half cf=V ...", V as %g with
 * the raw bits when it is a NaN, "<-- differs" when a column differs from E (the MSL specification and IEEE 754 with
 * safe math, "any" where it leaves the answer open; -0.0 and +0.0 compare equal). Last line "float: N entries,
 * D differ". Exit 0 whatever the answers; a pipeline that fails is one line with the error and the rest goes on.
 * --source prints the shader and exits before any Metal call. No retain/release: compiles under the build's
 * -fno-objc-arc and a -fobjc-arc syntax check alike. SPDX-License-Identifier: MIT
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IN_NAN   0x7fc00000u
#define IN_NNAN  0xffc00000u
#define IN_INF   0x7f800000u
#define IN_NINF  0xff800000u
#define IN_NZERO 0x80000000u
#define IN_ZERO  0x00000000u
#define IN_ONE   0x3f800000u
#define IN_TWO   0x40000000u
#define IN_2_2   0x400ccccdu /* 2.2f */
#define IN_HALF  0x3f000000u /* 0.5f */
#define IN_MONE  0xbf800000u /* -1.0f */
#define IN_QRT   0x3e800000u /* 0.25f */
#define IN_MQRT  0xbe800000u /* -0.25f */
#define IN_DEN   0x000116c2u /* 1e-40f, a float denormal */
#define IN_HTINY 0x33d6bf95u /* 1e-7f, near half's least denormal */
#define IN_HMAX  0x477fe000u /* 65504.0f, half's largest */
#define IN_HDEN  0x3380d959u /* 6e-8f, about half's least denormal */
/* The table, shared by the shader text (the switch cases below) and the C side (names, expects,
 * inputs). A row: index, name, expected answer with safe math (MSL + IEEE 754, "any" where open),
 * the MSL expression in x, y, z (T is float or half), three input bit patterns (a NaN and -0.0 keep
 * their sign), flags: HALF = half table only, FRAG = fragment only. */
#define FP_TABLE(X) \
	X(0, "saturate(NaN)", "0", saturate(x), IN_NAN, IN_ZERO, IN_ZERO, 0) X(1, "saturate(-NaN)", "0", saturate(x), IN_NNAN, IN_ZERO, IN_ZERO, 0) \
	X(2, "saturate(+inf)", "1", saturate(x), IN_INF, IN_ZERO, IN_ZERO, 0) X(3, "saturate(-inf)", "0", saturate(x), IN_NINF, IN_ZERO, IN_ZERO, 0) \
	X(4, "saturate(-0.0)", "0", saturate(x), IN_NZERO, IN_ZERO, IN_ZERO, 0) X(5, "max(NaN,0)", "0", max(x, T(0.0f)), IN_NAN, IN_ZERO, IN_ZERO, 0) \
	X(6, "max(-NaN,0)", "0", max(x, T(0.0f)), IN_NNAN, IN_ZERO, IN_ZERO, 0) X(7, "max(+inf,0)", "inf", max(x, T(0.0f)), IN_INF, IN_ZERO, IN_ZERO, 0) \
	X(8, "max(-inf,0)", "0", max(x, T(0.0f)), IN_NINF, IN_ZERO, IN_ZERO, 0) X(9, "max(-0.0,0)", "0", max(x, T(0.0f)), IN_NZERO, IN_ZERO, IN_ZERO, 0) \
	X(10, "max(0,NaN)", "0", max(T(0.0f), x), IN_NAN, IN_ZERO, IN_ZERO, 0) X(11, "max(0,-NaN)", "0", max(T(0.0f), x), IN_NNAN, IN_ZERO, IN_ZERO, 0) \
	X(12, "max(0,+inf)", "inf", max(T(0.0f), x), IN_INF, IN_ZERO, IN_ZERO, 0) X(13, "max(0,-inf)", "0", max(T(0.0f), x), IN_NINF, IN_ZERO, IN_ZERO, 0) \
	X(14, "max(0,-0.0)", "0", max(T(0.0f), x), IN_NZERO, IN_ZERO, IN_ZERO, 0) X(15, "min(NaN,1)", "1", min(x, T(1.0f)), IN_NAN, IN_ZERO, IN_ZERO, 0) \
	X(16, "min(-NaN,1)", "1", min(x, T(1.0f)), IN_NNAN, IN_ZERO, IN_ZERO, 0) X(17, "min(+inf,1)", "1", min(x, T(1.0f)), IN_INF, IN_ZERO, IN_ZERO, 0) \
	X(18, "min(-inf,1)", "-inf", min(x, T(1.0f)), IN_NINF, IN_ZERO, IN_ZERO, 0) X(19, "min(-0.0,1)", "0", min(x, T(1.0f)), IN_NZERO, IN_ZERO, IN_ZERO, 0) \
	X(20, "min(1,NaN)", "1", min(T(1.0f), x), IN_NAN, IN_ZERO, IN_ZERO, 0) X(21, "min(1,-NaN)", "1", min(T(1.0f), x), IN_NNAN, IN_ZERO, IN_ZERO, 0) \
	X(22, "min(1,+inf)", "1", min(T(1.0f), x), IN_INF, IN_ZERO, IN_ZERO, 0) X(23, "min(1,-inf)", "-inf", min(T(1.0f), x), IN_NINF, IN_ZERO, IN_ZERO, 0) \
	X(24, "min(1,-0.0)", "0", min(T(1.0f), x), IN_NZERO, IN_ZERO, IN_ZERO, 0) X(25, "clamp(NaN,0,1)", "0", clamp(x, T(0.0f), T(1.0f)), IN_NAN, IN_ZERO, IN_ZERO, 0) \
	X(26, "clamp(-NaN,0,1)", "0", clamp(x, T(0.0f), T(1.0f)), IN_NNAN, IN_ZERO, IN_ZERO, 0) X(27, "clamp(+inf,0,1)", "1", clamp(x, T(0.0f), T(1.0f)), IN_INF, IN_ZERO, IN_ZERO, 0) \
	X(28, "clamp(-inf,0,1)", "0", clamp(x, T(0.0f), T(1.0f)), IN_NINF, IN_ZERO, IN_ZERO, 0) X(29, "clamp(-0.0,0,1)", "0", clamp(x, T(0.0f), T(1.0f)), IN_NZERO, IN_ZERO, IN_ZERO, 0) \
	X(30, "0/0", "nan", x / y, IN_ZERO, IN_ZERO, IN_ZERO, 0) X(31, "1/0", "inf", x / y, IN_ONE, IN_ZERO, IN_ZERO, 0) \
	X(32, "0/inf", "0", x / y, IN_ZERO, IN_INF, IN_ZERO, 0) X(33, "0*inf", "nan", x * y, IN_ZERO, IN_INF, IN_ZERO, 0) \
	X(34, "0*NaN", "nan", x * y, IN_ZERO, IN_NAN, IN_ZERO, 0) X(35, "sqrt(0)", "0", sqrt(x), IN_ZERO, IN_ZERO, IN_ZERO, 0) \
	X(36, "sqrt(-1)", "nan", sqrt(x), IN_MONE, IN_ZERO, IN_ZERO, 0) X(37, "rsqrt(0)", "inf", rsqrt(x), IN_ZERO, IN_ZERO, IN_ZERO, 0) \
	X(38, "rsqrt(-1)", "nan", rsqrt(x), IN_MONE, IN_ZERO, IN_ZERO, 0) X(39, "powr(0,2.2)", "0", powr(x, y), IN_ZERO, IN_2_2, IN_ZERO, 0) \
	X(40, "pow(0,2.2)", "0", pow(x, y), IN_ZERO, IN_2_2, IN_ZERO, 0) X(41, "powr(0,0)", "any", powr(x, y), IN_ZERO, IN_ZERO, IN_ZERO, 0) \
	X(42, "pow(0,0)", "1", pow(x, y), IN_ZERO, IN_ZERO, IN_ZERO, 0) X(43, "powr(-1,2.2)", "any", powr(x, y), IN_MONE, IN_2_2, IN_ZERO, 0) \
	X(44, "pow(-1,2.2)", "nan", pow(x, y), IN_MONE, IN_2_2, IN_ZERO, 0) X(45, "powr(1,NaN)", "nan", powr(x, y), IN_ONE, IN_NAN, IN_ZERO, 0) \
	X(46, "pow(1,NaN)", "1", pow(x, y), IN_ONE, IN_NAN, IN_ZERO, 0) X(47, "powr(2,0.5)", "1.4142135623730951", powr(x, y), IN_TWO, IN_HALF, IN_ZERO, 0) \
	X(48, "pow(2,0.5)", "1.4142135623730951", pow(x, y), IN_TWO, IN_HALF, IN_ZERO, 0) X(49, "exp2(-inf)", "0", exp2(x), IN_NINF, IN_ZERO, IN_ZERO, 0) \
	X(50, "log2(0)", "-inf", log2(x), IN_ZERO, IN_ZERO, IN_ZERO, 0) X(51, "log2(-1)", "nan", log2(x), IN_MONE, IN_ZERO, IN_ZERO, 0) \
	X(52, "mix(NaN,1,1)", "nan", mix(x, y, z), IN_NAN, IN_ONE, IN_ONE, 0) X(53, "mix(1,NaN,0)", "nan", mix(x, y, z), IN_ONE, IN_NAN, IN_ZERO, 0) \
	X(54, "select(NaN>0.5)", "0", select(T(0.0f), T(1.0f), x > T(0.5f)), IN_NAN, IN_ZERO, IN_ZERO, 0) X(55, "select(NaN<0.5)", "0", select(T(0.0f), T(1.0f), x < T(0.5f)), IN_NAN, IN_ZERO, IN_ZERO, 0) \
	X(56, "select(NaN==NaN)", "0", select(T(0.0f), T(1.0f), x == x), IN_NAN, IN_ZERO, IN_ZERO, 0) X(57, "select(!(NaN>0.5))", "1", select(T(0.0f), T(1.0f), !(x > T(0.5f))), IN_NAN, IN_ZERO, IN_ZERO, 0) \
	X(58, "?:(NaN>0.5)", "0", (x > T(0.5f)) ? T(1.0f) : T(0.0f), IN_NAN, IN_ZERO, IN_ZERO, 0) X(59, "?:(NaN<0.5)", "0", (x < T(0.5f)) ? T(1.0f) : T(0.0f), IN_NAN, IN_ZERO, IN_ZERO, 0) \
	X(60, "?:(NaN==NaN)", "0", (x == x) ? T(1.0f) : T(0.0f), IN_NAN, IN_ZERO, IN_ZERO, 0) X(61, "?:(!(NaN>0.5))", "1", !(x > T(0.5f)) ? T(1.0f) : T(0.0f), IN_NAN, IN_ZERO, IN_ZERO, 0) \
	X(62, "isnan(NaN)", "1", T((isnan)(x)), IN_NAN, IN_ZERO, IN_ZERO, 0) X(63, "isinf(+inf)", "1", T((isinf)(x)), IN_INF, IN_ZERO, IN_ZERO, 0) \
	X(64, "step(0.5,NaN)", "1", step(T(0.5f), x), IN_NAN, IN_ZERO, IN_ZERO, 0) X(65, "smoothstep(0,1,NaN)", "0", smoothstep(T(0.0f), T(1.0f), x), IN_NAN, IN_ZERO, IN_ZERO, 0) \
	X(66, "sign(NaN)", "0", sign(x), IN_NAN, IN_ZERO, IN_ZERO, 0) X(67, "fract(-0.25)", "0.75", fract(x), IN_MQRT, IN_ZERO, IN_ZERO, 0) \
	X(68, "1e-40+0", "any", x + T(0.0f), IN_DEN, IN_ZERO, IN_ZERO, 0) X(69, "1e-40*1", "any", x * T(1.0f), IN_DEN, IN_ZERO, IN_ZERO, 0) \
	X(70, "1e-7h+0", "any", x + T(0.0f), IN_HTINY, IN_ZERO, IN_ZERO, HALF) X(71, "65504h*2", "inf", x * T(2.0f), IN_HMAX, IN_ZERO, IN_ZERO, HALF) \
	X(72, "1/6e-8h", "inf", T(1.0f) / x, IN_HDEN, IN_ZERO, IN_ZERO, HALF) X(73, "fma(0,inf,1)", "nan", fma(T(0.0f), y, T(1.0f)), IN_ZERO, IN_INF, IN_ZERO, 0) \
	X(74, "fwidth(const)", "0", fw, IN_QRT, IN_ZERO, IN_ZERO, FRAG)
/* The shader text: the same table expanded into the switch of a template function, so the
 * float and the half runs share one expression an entry. probe_cs is the compute stage (no
 * derivatives, so the FRAG row is left out); probe_fs is the fragment stage, computing fwidth
 * of the shared input in[8] before the switch — the same value in every pixel, in uniform
 * control flow. Buffer: in[0..3] target values (NaN, +inf, -1, 2), in[4..7] an opaque colour,
 * in[8] the shared value, then three floats an entry. */
#define FP_CS_0(idx, expr)    "    case " #idx ": return " #expr ";\n"
#define FP_CS_HALF(idx, expr) "    case " #idx ": return " #expr ";\n"
#define FP_CS_FRAG(idx, expr)
#define FP_CS(idx, name, expect, expr, xb, yb, zb, flags) FP_CS_##flags(idx, expr)
#define FP_FS(idx, name, expect, expr, xb, yb, zb, flags) "    case " #idx ": return " #expr ";\n"
static const char kShader[] =
	"#include <metal_stdlib>\n" "using namespace metal;\n"
	"template <typename T> T probe_cs(uint id, T x, T y, T z, T xs) {\n" "    switch (id) {\n"
	FP_TABLE(FP_CS) "    default: return T(0.0f); }\n}\n"
	"template <typename T> T probe_fs(uint id, T x, T y, T z, T xs) {\n" "    T fw = T(fwidth(xs));\n" "    switch (id) {\n"
	FP_TABLE(FP_FS) "    default: return T(0.0f); }\n}\n"
	"kernel void k_probe_f(constant float *in [[buffer(0)]], device float4 *out [[buffer(1)]], uint id [[thread_position_in_grid]]) {\n"
	"    out[id] = float4(probe_cs<float>(id, in[9+3*id], in[10+3*id], in[11+3*id], in[8]), 0.0f, 0.0f, 1.0f);\n}\n"
	"kernel void k_probe_h(constant float *in [[buffer(0)]], device float4 *out [[buffer(1)]], uint id [[thread_position_in_grid]]) {\n"
	"    out[id] = float4(float(probe_cs<half>(id, half(in[9+3*id]), half(in[10+3*id]), half(in[11+3*id]), half(in[8]))), 0.0f, 0.0f, 1.0f);\n}\n"
	"vertex float4 v_full(uint vid [[vertex_id]]) {\n"
	"    float2 p = vid == 0 ? float2(-1.0f, -1.0f) : (vid == 1 ? float2(3.0f, -1.0f) : float2(-1.0f, 3.0f)); return float4(p, 0.0f, 1.0f);\n}\n"
	"fragment float4 f_probe_f(float4 pos [[position]], constant float *in [[buffer(0)]]) {\n"
	"    uint id = uint(pos.x); return float4(probe_fs<float>(id, in[9+3*id], in[10+3*id], in[11+3*id], in[8]), 0.0f, 0.0f, 1.0f);\n}\n"
	"fragment float4 f_probe_h(float4 pos [[position]], constant float *in [[buffer(0)]]) {\n"
	"    uint id = uint(pos.x); return float4(float(probe_fs<half>(id, half(in[9+3*id]), half(in[10+3*id]), half(in[11+3*id]), half(in[8]))), 0.0f, 0.0f, 1.0f);\n}\n"
	"fragment float4 f_vals(constant float *in [[buffer(0)]]) { return float4(in[0], in[1], in[2], in[3]); }\n"
	"fragment float4 f_opaq(constant float *in [[buffer(0)]]) { return float4(in[4], in[5], in[6], in[7]); }\n";
enum { FP_HALF_ONLY = 1, FP_FRAG_ONLY = 2 };
#define FP_FLAG_0 0
#define FP_FLAG_HALF FP_HALF_ONLY
#define FP_FLAG_FRAG FP_FRAG_ONLY
struct fp_entry {
	const char *name, *expect;
	uint32_t in[3];
	unsigned flags;
};
#define FP_META(idx, name, expect, expr, xb, yb, zb, flags) \
	[idx] = { name, expect, { xb, yb, zb }, FP_FLAG_##flags },
static const struct fp_entry kEntries[] = { FP_TABLE(FP_META) };
#define N_ENTRIES (unsigned)(sizeof(kEntries) / sizeof(kEntries[0]))
static float kVals[8][N_ENTRIES][4]; /* columns cf cs ff fs, then the half four; [i][0] is the answer */
static bool kOk[8];
static const uint32_t kValBits[8] = { IN_NAN, IN_INF, IN_MONE, IN_TWO, IN_HALF, IN_QRT, IN_ONE, IN_ONE };
struct target_run {
	MTLPixelFormat fmt;
	unsigned blend, clear, fn, nch; /* blend 0 none, 1 source-over, 2 (One,Zero); clear 0 zero, 1 NaN, 2 +inf; fn 0 f_vals, 1 f_opaq */
	const char *label, *expect[4];
};
static const struct target_run kTargets[] = {
	{ MTLPixelFormatRGBA16Float, 0, 0, 0, 4, "RGBA16Float plain", { "nan", "inf", "-1", "2" } },
	{ MTLPixelFormatRG16Float, 0, 0, 0, 2, "RG16Float plain", { "nan", "inf" } },
	{ MTLPixelFormatRGBA8Unorm, 0, 0, 0, 4, "RGBA8Unorm plain", { "any", "255", "0", "255" } },
	{ MTLPixelFormatRGBA16Float, 1, 1, 1, 4, "RGBA16Float source-over clear=NaN", { "any", "any", "any", "any" } },
	{ MTLPixelFormatRGBA16Float, 1, 2, 1, 4, "RGBA16Float source-over clear=+inf", { "any", "any", "any", "any" } },
	{ MTLPixelFormatRGBA16Float, 2, 1, 1, 4, "RGBA16Float one-zero clear=NaN", { "any", "any", "any", "any" } },
	{ MTLPixelFormatRGBA16Float, 2, 2, 1, 4, "RGBA16Float one-zero clear=+inf", { "any", "any", "any", "any" } },
};
static void print_v(float v)
{
	uint32_t b;
	if (isnan(v)) {
		memcpy(&b, &v, sizeof(b)); printf("nan#%08x", b);
	} else printf("%g", (double)v);
}
/* "any" never differs; "nan"/"inf"/"-inf" compare by category; a number within 1e-6 relative. */
static bool differs(const char *expect, double v)
{
	char *end;
	double e = strtod(expect, &end);
	if (strcmp(expect, "any") == 0) return false;
	if (strcmp(expect, "nan") == 0) return !isnan(v);
	if (strcmp(expect, "inf") == 0 || strcmp(expect, "-inf") == 0)
		return v != (expect[0] == '-' ? -INFINITY : INFINITY);
	return *end == '\0' && (isnan(v) || fabs(v - e) > 1e-6 * fmax(1.0, fabs(e)));
}
static void err(NSError *e, const char *fmt, ...)
{
	va_list ap;
	printf("float: ERROR "); va_start(ap, fmt); vprintf(fmt, ap); va_end(ap);
	printf(": %s\n", e != nil ? [[e localizedDescription] UTF8String] : "failed");
}
static id<MTLRenderPipelineState> mkpipe(id<MTLDevice> dev, id<MTLFunction> vs, id<MTLFunction> fs,
					 MTLPixelFormat fmt, unsigned blend, NSError **error)
{
	MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
	rd.vertexFunction = vs; rd.fragmentFunction = fs;
	rd.colorAttachments[0].pixelFormat = fmt;
	if (blend != 0) {
		rd.colorAttachments[0].blendingEnabled = YES;
		rd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
		rd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
		rd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
		rd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
		rd.colorAttachments[0].destinationRGBBlendFactor = blend == 1 ? MTLBlendFactorOneMinusSourceAlpha : MTLBlendFactorZero;
		rd.colorAttachments[0].destinationAlphaBlendFactor = blend == 1 ? MTLBlendFactorOneMinusSourceAlpha : MTLBlendFactorZero;
	}
	return [dev newRenderPipelineStateWithDescriptor:rd error:error];
}
/* One compute dispatch of the table, n threads, each writing a float4; read back into vals. */
static bool run_compute(id<MTLDevice> dev, id<MTLComputePipelineState> pipe, id<MTLBuffer> in,
			id<MTLBuffer> out, unsigned n, void *vals)
{
	id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
	id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
	[enc setComputePipelineState:pipe];
	[enc setBuffer:in offset:0 atIndex:0];
	[enc setBuffer:out offset:0 atIndex:1];
	[enc dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
	[enc endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	if ([cb status] != MTLCommandBufferStatusCompleted) return false;
	memcpy(vals, [out contents], n * 16);
	return true;
}
/* One draw of a full-screen triangle into a w x h target of format fmt, cleared per `clear`
 * (0 zero, 1 NaN, 2 +inf), `buf` at fragment buffer 0; read back into `out` (w*h*bpp bytes). */
static bool run_draw(id<MTLDevice> dev, id<MTLRenderPipelineState> pipe, id<MTLBuffer> buf,
		     MTLPixelFormat fmt, unsigned w, unsigned h, unsigned clear, unsigned bpp, void *out)
{
	MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
	MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
	id<MTLCommandBuffer> cb;
	id<MTLRenderCommandEncoder> enc;
	id<MTLTexture> tex;
	desc.usage = MTLTextureUsageRenderTarget; desc.storageMode = MTLStorageModeShared;
	if ((tex = [dev newTextureWithDescriptor:desc]) == nil) return false;
	pass.colorAttachments[0].texture = tex;
	pass.colorAttachments[0].loadAction = MTLLoadActionClear;
	pass.colorAttachments[0].storeAction = MTLStoreActionStore;
	pass.colorAttachments[0].clearColor = clear == 1 ? MTLClearColorMake(NAN, NAN, NAN, NAN)
		: clear == 2 ? MTLClearColorMake(INFINITY, INFINITY, INFINITY, INFINITY) : MTLClearColorMake(0, 0, 0, 0);
	cb = [[dev newCommandQueue] commandBuffer];
	enc = [cb renderCommandEncoderWithDescriptor:pass];
	[enc setRenderPipelineState:pipe];
	[enc setFragmentBuffer:buf offset:0 atIndex:0];
	[enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
	[enc endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	if ([cb status] != MTLCommandBufferStatusCompleted) return false;
	[tex getBytes:out bytesPerRow:w * bpp fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
	return true;
}
int main(int argc, char **argv)
{
	@autoreleasepool {
		id<MTLDevice> dev;
		NSError *error = nil;
		id<MTLLibrary> lib[2] = { nil, nil };
		id<MTLFunction> vs, fv, fo, fn;
		id<MTLBuffer> inB, outB;
		id<MTLComputePipelineState> cp; id<MTLRenderPipelineState> rp;
		uint32_t *in; unsigned char tb[16] = { 0 };
		unsigned i, n = N_ENTRIES, d = 0; int mode, prec;
		const char *mn[2] = { "fast", "safe" }, *pn[2] = { "float", "half" }, *cl[4] = { "cf", "cs", "ff", "fs" };
		setvbuf(stdout, NULL, _IOLBF, 0);
		if (argc > 1 && strcmp(argv[1], "--source") == 0) { fputs(kShader, stdout); return 0; }
		if (argc > 1) { fprintf(stderr, "usage: %s [--source]\n", argv[0]); return 2; }
		if ((dev = MTLCreateSystemDefaultDevice()) == nil) { printf("float: ERROR no Metal device\n"); return 0; }
		printf("device: %s\n", [[dev name] UTF8String]);
		/* in[0..7] target values and opaque colour, in[8] the shared value, then 3 floats an entry */
		if ((in = calloc(9 + 3 * n, sizeof(*in))) == NULL) { printf("float: ERROR out of memory\n"); return 0; }
		memcpy(in, kValBits, sizeof(kValBits));
		in[8] = IN_QRT;
		for (i = 0; i < n; i++) memcpy(in + 9 + 3 * i, kEntries[i].in, sizeof(kEntries[i].in));
		inB = [dev newBufferWithBytes:in length:(9 + 3 * n) * sizeof(*in) options:0];
		outB = [dev newBufferWithLength:n * 16 options:0];
		free(in);
		if (inB == nil || outB == nil) { printf("float: ERROR cannot make the buffers\n"); return 0; }
		/* mode 0 fast, 1 safe; column = (prec ? 4 : 0) + mode compute, (prec ? 6 : 2) + mode fragment */
		for (mode = 0; mode < 2; mode++) {
			MTLCompileOptions *opt = [MTLCompileOptions new];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
			if (@available(macOS 15.0, *)) {
				opt.mathMode = mode == 0 ? MTLMathModeFast : MTLMathModeSafe;
			} else
#endif
				opt.fastMathEnabled = mode == 0;
#pragma clang diagnostic pop
			lib[mode] = [dev newLibraryWithSource:[NSString stringWithUTF8String:kShader] options:opt error:&error];
			if (lib[mode] == nil) err(error, "library %s", mn[mode]);
		}
		vs = [(lib[1] ? lib[1] : lib[0]) newFunctionWithName:@"v_full"];
		fv = [(lib[1] ? lib[1] : lib[0]) newFunctionWithName:@"f_vals"];
		fo = [(lib[1] ? lib[1] : lib[0]) newFunctionWithName:@"f_opaq"];
		for (prec = 0; prec < 2; prec++) {
			for (mode = 0; mode < 2; mode++) {
				unsigned cc = (unsigned)(prec ? 4 : 0) + (unsigned)mode;
				unsigned fc = (unsigned)(prec ? 6 : 2) + (unsigned)mode;
				if (lib[mode] == nil) continue;
				fn = [lib[mode] newFunctionWithName:prec ? @"k_probe_h" : @"k_probe_f"];
				cp = fn != nil ? [dev newComputePipelineStateWithFunction:fn error:&error] : nil;
				if (cp == nil) err(fn != nil ? error : nil, "compute %s %s", mn[mode], pn[prec]);
				else if (run_compute(dev, cp, inB, outB, n, kVals[cc])) kOk[cc] = true;
				else err(nil, "compute %s %s: no completion", mn[mode], pn[prec]);
				fn = [lib[mode] newFunctionWithName:prec ? @"f_probe_h" : @"f_probe_f"];
				rp = fn != nil && vs != nil ? mkpipe(dev, vs, fn, MTLPixelFormatRGBA32Float, 0, &error) : nil;
				if (rp == nil) err(fn != nil ? error : nil, "fragment %s %s", mn[mode], pn[prec]);
				else if (run_draw(dev, rp, inB, MTLPixelFormatRGBA32Float, n, 1, 0, 16, kVals[fc])) kOk[fc] = true;
				else err(nil, "fragment %s %s: no completion", mn[mode], pn[prec]);
			}
		}
		for (i = 0; i < n; i++) {
			const struct fp_entry *e = &kEntries[i];
			unsigned c; int diff = 0;
			printf("float: %s | expect %s | ", e->name, e->expect);
			for (c = 0; c < 8; c++) {
				if (c == 4) printf("| half ");
				printf("%s=", cl[c & 3]);
				if ((c < 4 && (e->flags & FP_HALF_ONLY)) || ((e->flags & FP_FRAG_ONLY) && (c % 4) < 2) ||
				    !kOk[c]) {
					printf("- ");
					continue;
				}
				print_v(kVals[c][i][0]);
				putchar(' ');
				diff += differs(e->expect, kVals[c][i][0]);
			}
			printf("%s\n", diff ? "<-- differs" : "");
			d += (diff != 0);
		}
		for (i = 0; i < sizeof(kTargets) / sizeof(kTargets[0]); i++) {
			const struct target_run *row = &kTargets[i];
			unsigned c; int diff = 0;
			rp = mkpipe(dev, vs, row->fn ? fo : fv, row->fmt, row->blend, &error);
			if (rp == nil) { err(error, "target %s", row->label); continue; }
			printf("target: %s | expect", row->label);
			for (c = 0; c < row->nch; c++) printf(" %s", row->expect[c]);
			printf(" |");
			if (!run_draw(dev, rp, inB, row->fmt, 1, 1, row->clear,
				      row->fmt == MTLPixelFormatRGBA16Float ? 8 : 4, tb)) {
				printf(" ERROR no completion\n");
				continue;
			}
			for (c = 0; c < row->nch; c++) {
				double v;
				if (row->fmt == MTLPixelFormatRGBA8Unorm) {
					v = tb[c];
				} else {
					_Float16 h;
					memcpy(&h, tb + 2 * c, sizeof(h));
					v = (float)h;
				}
				printf(" %c=", "rgba"[c]);
				print_v((float)v);
				diff += differs(row->expect[c], v);
			}
			printf("%s\n", diff ? " <-- differs" : "");
		}
		printf("float: %u entries, %u differ\n", n, d);
		return 0;
	}
}
