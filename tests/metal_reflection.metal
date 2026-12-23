/*
 * The functions of tests/test_air_reflect.py: arguments of every kind, whose reflection
 * tests/metal_reflection_host.m compares with Apple's.
 *
 * SPDX-License-Identifier: MIT
 */

#include <metal_stdlib>
#include <metal_raytracing>
using namespace metal;

enum Mode : ushort { ModeA, ModeB };

struct Light {
	float4 color;
	float3 position;
	packed_float3 direction;
	float4x4 matrix;
	int n[4];
};

struct Inner {
	half2 h;
	half3x3 hm;
	uchar4 bytes[2];
};

struct Uniforms {
	float4x4 mvp;
	Light lights[8];
	float2 size;
	bool on;
	Inner inner;
	Mode mode;
	ulong big;
	float grid[3][5];
	packed_half3 ph;
	packed_uchar4 pu;
	bool3 b3;
	char c;
	short2 s2;
	long2 l2;
	bfloat bf;
	bfloat4 bf4;
	float2x3 m23;
	half4x2 h42;
	atomic_uint at;
	packed_short2 ps;
};

struct Empty {};

struct Union {
	union {
		float4 v;
		uint a[4];
	};
	float tail;
};

struct Leaf {
	float4 c;
	packed_float3 p[3];
};

struct Corner {
	float3 position [[attribute(0)]];
	float2 uv [[attribute(1)]];
	half4 color [[attribute(5)]];
};

struct Varying {
	float4 position [[position]];
	float2 uv;
};

vertex Varying meshes(Corner in [[stage_in]], constant Uniforms &u [[buffer(1)]],
		      device const float4 *x [[buffer(2)]], constant float &unused [[buffer(3)]],
		      uint id [[vertex_id]])
{
	return {u.mvp * float4(in.position, 1) + x[id] + u.lights[1].color, in.uv};
}

vertex Varying plain_vertex(uint id [[vertex_id]], constant packed_float3 *p [[buffer(0)]],
			    constant half4 &c [[buffer(7)]], constant uchar &small [[buffer(8)]])
{
	return {float4(p[id], c.x), float2(small)};
}

/* attributes 1 and 5 share a buffer, and 1 is not read */
vertex Varying partly(Corner in [[stage_in]], constant float4x4 &m [[buffer(0)]])
{
	return {m * float4(in.position, 1), float2(in.color.xy)};
}

fragment float4 flat_fragment(Varying in [[stage_in]], constant Leaf *leaves [[buffer(0)]])
{
	return in.uv.xyxy + leaves[2].c;
}

fragment float4 textures(Varying in [[stage_in]], constant Uniforms &u [[buffer(0)]],
			 texture2d<float> t [[texture(0)]], depth2d<float> d [[texture(1)]],
			 texturecube<half> c [[texture(3)]], sampler s [[sampler(0)]],
			 texture2d<float> unused [[texture(4)]], texture2d_array<uint> a [[texture(6)]],
			 texture3d<int> volume [[texture(7)]], sampler s2 [[sampler(4)]],
			 texture2d_ms<float> ms [[texture(8)]], texture_buffer<float> tb [[texture(9)]],
			 texture1d<float> t1 [[texture(10)]], depthcube_array<float> dca [[texture(11)]],
			 depth2d_ms<float> dms [[texture(12)]],
			 texture2d_ms_array<float> msa [[texture(13)]],
			 array<sampler, 2> ss [[sampler(6)]],
			 array<depth2d<float>, 2> das [[texture(20)]], constant Union &un [[buffer(4)]],
			 constant Empty &em [[buffer(5)]], constant array<float, 4> &arr [[buffer(7)]])
{
	return t.sample(s, in.uv) * u.lights[0].color + d.sample(s2, in.uv) +
	       float4(c.sample(s, float3(1))) + float4(a.read(uint2(0), 1)) +
	       float4(volume.read(uint3(0))) + ms.read(uint2(0), 0) + tb.read(0u) + t1.read(0u) +
	       dca.sample(s, float3(0), 0) + dms.read(uint2(0), 0) + msa.read(uint2(0), 0, 0) +
	       das[1].sample(ss[1], in.uv) + un.v + arr[2];
}

kernel void compute(device float *o [[buffer(0)]], texture2d<float, access::write> w [[texture(0)]],
		    texture2d<float, access::read_write> rw [[texture(1)]],
		    threadgroup float3 *tg [[threadgroup(0)]], constant Light &l [[buffer(2)]],
		    device atomic_uint *count [[buffer(4)]], threadgroup Inner *ti [[threadgroup(1)]],
		    uint2 g [[thread_position_in_grid]],
		    array<texture2d<float>, 3> list [[texture(5)]],
		    device const Uniforms *many [[buffer(9)]], device uchar *bytes [[buffer(10)]],
		    array<texture2d<float, access::write>, 2> wl [[texture(9)]],
		    device void *vp [[buffer(12)]], constant Mode &mode [[buffer(13)]])
{
	tg[0] = l.position;
	ti[0].h = 1;
	atomic_fetch_add_explicit(count, 1, memory_order_relaxed);
	bytes[1] = 2;
	((device uint *)vp)[1] = 1;
	o[g.x] = l.color.x + tg[0].x + list[1].read(g).x + ti[0].h.x + many[1].grid[1][2] + mode;
	w.write(1, g);
	rw.write(1, g);
	wl[1].write(1, g);
}

struct Pixels {
	rgba8unorm<half4> a;
	rg11b10f<float3> b;
	r16snorm<float> c;
	rgb10a2<half4> d;
	srgba8unorm<float4> e;
	rgb9e5<half3> f;
	r8unorm<half> g;
	r8snorm<float> h;
	r16unorm<float> i;
	rg8unorm<half2> j;
	rg8snorm<float2> k;
	rg16unorm<float2> l;
	rg16snorm<float2> m;
	rgba8snorm<half4> n;
	rgba16unorm<float4> o;
	rgba16snorm<float4> p;
	float q;
	rgba8unorm<half4> list[3];
};

enum class Kind : uint { x };

struct Odd {
	Kind k;
	float4 rows[2][3];
	Leaf grid[2][2];
	vec<float, 3> gv;
	matrix<half, 2, 4> hm;
	packed_float4 pf4;
	packed_int2 pi2;
	packed_uint3 pu3;
	simd::float4 sf;
	bool flags[8];
	uint8_t u8;
	int64_t i64;
	size_t sz;
	bool4 b4;
	packed_bool2 pb2;
	packed_bfloat3 pbf;
	ushort3 us3;
	char4 c4;
	ulong4 ul4;
	float3x2 m32;
	float3x3 m33;
	float4x3 m43;
	float3x4 m34;
	half2x2 h22;
};

kernel void odd_types(device Pixels *px [[buffer(0)]], constant Odd &o [[buffer(1)]],
		      device rgba8unorm<half4> *rp [[buffer(2)]],
		      constant float (&arr [[buffer(3)]])[4], constant Leaf (&larr [[buffer(4)]])[4],
		      constant Leaf (*lp [[buffer(5)]])[2], constant bool &b [[buffer(6)]],
		      constant bool3 &b3 [[buffer(7)]], device volatile atomic_int &ai [[buffer(8)]],
		      constant Kind &kk [[buffer(9)]], device coherent float *coh [[buffer(10)]],
		      constant void *cv [[buffer(11)]], uint i [[thread_position_in_grid]])
{
	px[i].a = half4(o.rows[1][2]) + rp[i];
	px[i].q = arr[2] + larr[1].c.x + lp[1][1].c.x + b + b3.x + coh[1];
}

kernel void tables(visible_function_table<float(float)> t [[buffer(0)]],
		   raytracing::instance_acceleration_structure as [[buffer(1)]],
		   raytracing::primitive_acceleration_structure pas [[buffer(2)]],
		   raytracing::intersection_function_table<raytracing::triangle_data> ift [[buffer(3)]],
		   device float *o [[buffer(4)]])
{
	o[0] = t[0](1);
}

/* argument buffers: handles, values, structs of both, and arrays of all three */
struct Material {
	texture2d<float> a;
	sampler s;
};

struct Mixed {
	float a;
	texture2d<float> t;
	float4 b;
};

struct Deep {
	float4 f;
	Mixed m;
};

struct Arguments {
	texture2d<float> ts[4];
	sampler ss[3];
	Material ms[4];
	array<Material, 2> am;
	array<array<texture2d<half>, 2>, 3> aa;
	array<sampler, 3> as;
	visible_function_table<float(float)> vft;
	raytracing::instance_acceleration_structure ias;
	raytracing::primitive_acceleration_structure pas;
	raytracing::intersection_function_table<> ift;
	command_buffer cbs[2];
	render_pipeline_state rps;
	compute_pipeline_state cps;
	depth_stencil_state dss;
	device float *ps[4];
	array<device float *, 4> bufs;
	constant Material *m;
	const device float4x4 *mats;
	device void *vp;
	device atomic_uint *at;
	atomic_uint inlat;
	rgba8unorm<half4> px;
	device rgba8unorm<half4> *ppx;
	rgba8unorm<half4> pxs[3];
	device rgba8unorm<half4> *ppxs[2];
	Pixels pixels;
	Mixed mix[3];
	Deep deep[2];
	Leaf leaf[2];
	device Leaf *leaves;
	constant Leaf &one;
	depth2d<float, access::sample> d;
	texture2d<half, access::write> w;
	float vals[6];
	Leaf inl [[id(200)]];
};

kernel void argument_buffer(constant Arguments &a [[buffer(0)]], constant Material &m [[buffer(2)]],
			    device float *o [[buffer(8)]])
{
	o[0] = a.ps[1][0] + a.mix[1].a + a.leaves[1].c.x;
}

struct Node {
	float v;
	device Node *next;
	device float4 *data;
};

kernel void nodes(device Node *head [[buffer(0)]], uint i [[thread_position_in_grid]])
{
	head[i].v = head[i].next->v;
}

kernel void small(texture2d<ushort> us [[texture(0)]], constant packed_float3 (&v [[buffer(0)]])[3],
		  threadgroup uint &tu [[threadgroup(0)]], threadgroup const bool *tb [[threadgroup(2)]],
		  threadgroup uchar *tc [[threadgroup(3)]])
{
	tu = us.read(uint2(0)).x;
}

struct Staged {
	float3 position [[attribute(0)]];
	float2 uv [[attribute(1)]];
};

kernel void staged(Staged in [[stage_in]], device float4 *o [[buffer(0)]],
		   uint i [[thread_position_in_grid]])
{
	o[i] = float4(in.position, 1);
}

constant bool first [[function_constant(0)]];
constant bool second = !first;
constant uint place [[function_constant(1)]];

kernel void special(device float *o [[buffer(0)]],
		    constant float4 &a [[buffer(1), function_constant(first)]],
		    constant float4 &b [[buffer(2), function_constant(second)]],
		    texture2d<float> t [[texture(place)]], uint2 g [[thread_position_in_grid]])
{
	float r = 0;

	if (first) {
		r += a.x;
	}
	if (second) {
		r += b.y;
	}
	o[g.x] = r + t.read(g).x;
}

/* a post-tessellation vertex function: attributes of the control points and of the patch */
struct ControlPoint {
	float3 position [[attribute(0)]];
	float2 uv [[attribute(1)]];
};

struct Patch {
	patch_control_point<ControlPoint> points;
	float4 whole [[attribute(5)]];
};

[[patch(triangle, 3)]] vertex Varying tessellated(Patch p [[stage_in]],
						  float3 at [[position_in_patch]],
						  constant float4x4 &m [[buffer(0)]])
{
	return {m * float4(p.points[0].position * at.x, 1) + p.whole, p.points[2].uv};
}
