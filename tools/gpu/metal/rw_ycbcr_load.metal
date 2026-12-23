/*
 * rw_ycbcr_load.metal: a Y'CbCr surface as RGB, into the picture that stands for it as a render
 * target (ycbcr_target.h). Not limited to what RGB can show: a pixel that nothing is drawn into has
 * to give the same codes again. One entry point a file, as libdtv-air wants.
 *
 * After Project Malum 0928d99 (mfcs_ycbcr.metal), MIT.
 *
 * SPDX-License-Identifier: MIT
 */

#include <metal_stdlib>
using namespace metal;
#include "ycbcr_numbers.h"

fragment float4 rw_ycbcr_load_fragment(float4 position [[position]],
				       constant ycbcr_numbers &n [[buffer(0)]],
				       texture2d<float> luma [[texture(0)]],
				       texture2d<float> chroma [[texture(1)]])
{
	const uint2 at = uint2(position.xy);
	const float4 codes =
	    float4(luma.read(at).r * n.scale.x, chroma.read(at / n.size.zw).rg * n.scale.x, 1.0f);

	return float4(dot(codes, n.red), dot(codes, n.green), dot(codes, n.blue), 1.0f);
}
