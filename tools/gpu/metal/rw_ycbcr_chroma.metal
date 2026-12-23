/*
 * rw_ycbcr_chroma.metal: the chroma of a picture drawn for a Y'CbCr surface, into the surface's
 * second plane (ycbcr_target.h): each sample is the mean of the pixels it covers. One entry point a
 * file, as libdtv-air wants.
 *
 * SPDX-License-Identifier: MIT
 */

#include <metal_stdlib>
using namespace metal;
#include "ycbcr_numbers.h"

static float2 chroma_of(uint2 at, float2 was, constant ycbcr_numbers &n, texture2d<float> picture)
{
	/* at an odd edge the last pixel counts twice, which leaves the mean as it is */
	const float3 rgb = picture.read(min(at, n.size.xy - 1u)).rgb;
	const float3 shown = saturate(rgb);
	const float2 exact = float2(dot(float4(rgb, 1.0f), n.cb), dot(float4(rgb, 1.0f), n.cr));

	/* a pixel nothing was drawn into, of a colour RGB cannot show (rw_ycbcr_luma.metal) */
	if (any(shown != rgb) && all(abs(exact - was) < n.scale.y)) {
		return was;
	}
	return float2(dot(float4(shown, 1.0f), n.cb), dot(float4(shown, 1.0f), n.cr));
}

fragment float4 rw_ycbcr_chroma_fragment(float4 position [[position]], float4 plane [[color(0)]],
					 constant ycbcr_numbers &n [[buffer(0)]],
					 texture2d<float> picture [[texture(0)]])
{
	const uint2 first = uint2(position.xy) * n.size.zw;
	const uint2 last = first + n.size.zw - 1u;
	const float2 was = plane.rg * n.scale.x;
	/* four pixels, or one or two of them several times */
	const float2 sum =
	    chroma_of(first, was, n, picture) + chroma_of(uint2(last.x, first.y), was, n, picture) +
	    chroma_of(uint2(first.x, last.y), was, n, picture) + chroma_of(last, was, n, picture);
	const float2 code = sum * 0.25f;
	/* (blue and red at their most are half a code over the last one of a full range) */
	const float2 whole = min(floor(code + 0.5f), floor(n.scale.x));

	return float4(select(whole / n.scale.x, plane.rg, abs(code - was) < 0.5f), 0.0f, 0.0f);
}
