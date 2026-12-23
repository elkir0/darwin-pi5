/*
 * rw_ycbcr_luma.metal: the luma of a picture drawn for a Y'CbCr surface, into the surface's first
 * plane (ycbcr_target.h). One entry point a file, as libdtv-air wants.
 *
 * SPDX-License-Identifier: MIT
 */

#include <metal_stdlib>
using namespace metal;
#include "ycbcr_numbers.h"

fragment float4 rw_ycbcr_luma_fragment(float4 position [[position]], float4 plane [[color(0)]],
				       constant ycbcr_numbers &n [[buffer(0)]],
				       texture2d<float> picture [[texture(0)]],
				       texture2d<float> chroma [[texture(1)]])
{
	const uint2 at = uint2(position.xy);
	const float3 rgb = picture.read(at).rgb;
	const float3 shown = saturate(rgb);
	const float was = plane.r * n.scale.x;

	/* A pixel nothing was drawn into holds the colour of its own code, and gives that code
	 * again; but a colour RGB cannot show, which a surface may hold, would come back limited:
	 * it is known by its three codes. The chroma is still the old one here: this is drawn
	 * before it. */
	if (any(shown != rgb)) {
		const float4 colour = float4(rgb, 1.0f);
		const float3 exact =
		    float3(dot(colour, n.luma), dot(colour, n.cb), dot(colour, n.cr));
		const float3 old = float3(was, chroma.read(at / n.size.zw).rg * n.scale.x);

		if (all(abs(exact - old) < n.scale.y)) {
			return plane;
		}
	}
	const float code = dot(float4(shown, 1.0f), n.luma);

	/* (as it is, and not rounded: the 6 bits under a 10-bit code are the surface's too) */
	return abs(code - was) < 0.5f ? plane : float4(floor(code + 0.5f) / n.scale.x);
}
