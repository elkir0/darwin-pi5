/*
 * rw_null.metal — stand-in fragment shader for CoreAnimation's generic uber shader
 * (dtvmetal_generic=2, the default): discards every fragment and draws nothing.
 *
 * Ported from oosexgang/hakios-xnu-kernel (components/metal/src/rw_null.metal).
 * Copyright (c) 2026 HakiOS contributors; modifications (c) 2026 DarwinTV contributors
 * SPDX-License-Identifier: APSL-2.0
 */

#include <metal_stdlib>
using namespace metal;

fragment half4 rw_null_fragment()
{
	discard_fragment();
	return half4(0);
}
