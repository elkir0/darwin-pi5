/*
 * rw_depth.metal: the fragment shader of a pipeline that has none, a depth-only pass such as a shadow map:
 * it writes no colour and discards nothing, so that the depth is kept. In a file of its own because libdtv-air
 * takes the module's one entry point.
 *
 * SPDX-License-Identifier: MIT
 */

#include <metal_stdlib>
using namespace metal;

fragment void rw_depth_fragment()
{
}
