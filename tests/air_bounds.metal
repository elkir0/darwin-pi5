// tests/air_bounds.metal: the vertex stages of tests/test_air_bounds.py (tests/air_bounds_host.c).
// Each is a way to calculate a position, made into two vertex functions: `NAME` draws with it, and
// `NAME_probe` hands the same value to the fragment stage as a colour, out of a point in the middle
// of the attachment, so that the GPU's own answer can be read back for one vertex.
//
// SPDX-License-Identifier: MIT

#include <metal_stdlib>
using namespace metal;

struct Uniforms {
    float4x4 matrix;
    float4 colour;
    uint turns;
    uint flag;
    float scale;
    float goal;
    uint pad[4];
};

struct Pulled {
    packed_float3 at;
    uint colour;
};

struct In {
    float4 position [[attribute(0)]];
    float2 offset [[attribute(1)]];
    float4 extra [[attribute(2)]];
    uint4 whole [[attribute(3)]];
    float4 each [[attribute(4)]];   // per instance, one element for two of them
};

struct Members {
    constant Uniforms *uniforms [[id(0)]];
    const device Pulled *pulled [[id(1)]];
};

struct Out {
    float4 position [[position]];
    float4 colour;
};

struct Probe {
    float4 position [[position]];
    float4 value [[flat]];
};

static float4 colour_of(uint v, uint i)
{
    return float4(float(v % 5) * 0.25, float(v % 3) * 0.5, float(i % 4) * 0.25 + 0.25, 1);
}

#define GIVEN                                                                                      \
    In in [[stage_in]], uint vid [[vertex_id]], uint iid [[instance_id]],                          \
        uint base_i [[base_instance]], constant Uniforms &u [[buffer(0)]],                         \
        const device Pulled *pulled [[buffer(1)]], constant float4x4 *bones [[buffer(2)]]

#define STAGE(NAME, BODY)                                                                          \
    static float4 NAME##_at(In in, uint vid, uint iid, uint base_i, constant Uniforms &u,          \
                            const device Pulled *pulled, constant float4x4 *bones) BODY            \
    vertex Out NAME(GIVEN)                                                                         \
    {                                                                                              \
        return {NAME##_at(in, vid, iid, base_i, u, pulled, bones), colour_of(vid, iid)};           \
    }                                                                                              \
    vertex Probe NAME##_probe(GIVEN)                                                               \
    {                                                                                              \
        return {float4(0, 0, 0, 1), NAME##_at(in, vid, iid, base_i, u, pulled, bones)};            \
    }

constant float2 corners[6] = {{-1, -1}, {1, -1}, {-1, 1}, {-1, 1}, {1, -1}, {1, 1}};

STAGE(raw, { return in.position; })

STAGE(by_matrix, { return u.matrix * in.position; })

STAGE(offsets, { return u.matrix * (in.position + float4(in.offset, 0, 0)); })

STAGE(extra, { return float4(in.position.xy + in.extra.xy * 0.25, in.extra.z, 1.5 + in.extra.w * 0.25); })

STAGE(whole, { return float4(float2(in.whole.xy) * u.scale - 1.0, 0, 1.0 + float(in.whole.w & 3)); })

STAGE(pull, { return u.matrix * float4(float3(pulled[vid].at), 1); })

STAGE(table, { return float4(corners[vid % 6] * u.scale + u.colour.xy, 0, 1); })

STAGE(instances, {
    return float4(corners[vid % 6] * 0.1 + float3(pulled[iid].at).xy, 0, 1.0 + 0.125 * float(base_i));
})

STAGE(each, { return float4(in.position.xy * 0.5 + in.each.xy, 0, in.each.w); })

STAGE(branch, {
    float4 p = in.position;
    if (vid & 1) {
        p = u.matrix * p;
        if (u.flag > 3)
            p.xy += float3(pulled[vid].at).yx;
    } else if (p.x > u.goal) {
        p.xy = p.yx * 0.75;
    } else {
        p.w += 0.5;
    }
    return p;
})

STAGE(chosen, {
    float4 p = select(in.position, in.position.yxwz, in.position > float4(0.3));
    p.xy = clamp(p.xy, -0.75, 0.8) + (iid == (vid & 3) ? 0.25 : 0.0) + sign(in.offset) * 0.1;
    return float4(min(p.x, in.offset.x), max(p.y, in.offset.y), 0, abs(p.w) + 1);
})

STAGE(turns, {
    float4 p = in.position;
    for (uint i = 0; i < u.turns; i++) {
        if ((i ^ vid) == 2)
            continue;
        p = p + (bones[i & 7] * p) * 0.125;
        if (p.x > u.goal)
            break;
    }
    return p;
})

STAGE(curves, {
    float a = in.offset.x * 3.0;
    float2 d = normalize(in.position.xy + float2(2, 0.5));
    float s = sqrt(abs(in.offset.y) + 0.1) + exp2(in.offset.x) * 0.125 + log2(in.position.w + 1.0) * 0.1;
    return float4(cos(a) * d.x + 0.1 * s, sin(a) * d.y - 0.1 * pow(s, 1.5), 0,
                  1.0 + rsqrt(length(in.offset) + 1.0) + fract(in.offset.x * 0.3 + 5.1) * 0.01);
})

STAGE(steps, {
    float2 cell = floor(in.offset * 7.3) + ceil(in.position.xy * 2.7) + rint(in.position.yx * 3.1);
    return float4(cell * 0.05 + trunc(in.offset.yx * 2.9) * 0.1, 0, 1.5 + in.offset.y - floor(in.offset.y));
})

STAGE(bits, {
    uint n = popcount(vid * 0x9e3779b9u) + (reverse_bits(vid) >> 30) + extract_bits(pulled[vid].colour, 3, 4);
    float4 unpacked = unpack_unorm4x8_to_float(pulled[vid].colour);
    return float4(float(n) * 0.02 - 0.5 + unpacked.x, unpacked.y - float(int(vid) - 3) * 0.1, 0, 1.25);
})

STAGE(halves, {
    half2 h = half2(in.offset) * 0.5h + half2(in.position.xy);
    half w = half(in.position.w) + 0.25h;
    return float4(float2(h * h + 0.125h), 0, float(w) + 1.0);
})

STAGE(wide, {
    ulong n = (ulong(vid) + 5ul) * 0x100000003ul;
    return float4(float(uint(n >> 32)) * 0.05 - 0.5, float(uint(n) & 31u) * 0.03 - 0.5, 0, 1);
})

STAGE(divided, {
    float z = in.position.x * 0.5 + 2.5;
    return float4(in.position.xy / z, 0, 1.0 / (z + in.offset.y));
})

// what is not followed, or not always

STAGE(closely, { return float4(in.position.xy * (in.position.x * u.scale == u.goal ? 0.5 : 0.25), 0, 1); })

STAGE(outside, { return float4(float3(pulled[vid + 100000].at) + in.position.xyz, 1); })

STAGE(endless, {
    float2 p = in.position.xy;
    for (uint i = 0; i < u.turns * 50; i++)
        p = p * 0.99 + float2(bones[i & 7][0].xy) * 0.01;
    return float4(p, 0, 1);
})

vertex Out from_texture(GIVEN, texture2d<float> t [[texture(0)]])
{
    return {in.position + t.read(uint2(vid, 0)), colour_of(vid, iid)};
}

vertex Out writes(GIVEN, device uint *log [[buffer(4)]])
{
    log[vid & 15] = vid;
    return {in.position, colour_of(vid, iid)};
}

// its members, out of an argument buffer
vertex Out members(In in [[stage_in]], uint vid [[vertex_id]], uint iid [[instance_id]],
                   constant Members &m [[buffer(3)]])
{
    return {m.uniforms->matrix * float4(float3(m.pulled[vid].at), 1), colour_of(vid, iid)};
}

fragment float4 paint(Out in [[stage_in]])
{
    return in.colour;
}

fragment float4 value(Probe in [[stage_in]])
{
    return in.value;
}

kernel void move(device Pulled *pulled [[buffer(0)]], uint n [[thread_position_in_grid]])
{
    pulled[n].at = packed_float3(float3(pulled[n].at) * 0.5);
}
