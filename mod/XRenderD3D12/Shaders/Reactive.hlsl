// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: Reactive.hlsl
//	Description: The upscaler's reactive mask (d3d12_UpscaleReactive,
//	Reactive.cpp; Reactive.hlsli), a thread a pixel of the scene:
//	  t0 the scene's colours, t1 the same before its particles,
//	  t2 the depth for the upscaler, t3 the same before the particles,
//	  u0 the mask (R8_UNORM).
//
//////////////////////////////////////////////////////////////////////

#include "Reactive.hlsli"

Texture2D<float4> g_Color : register(t0);
Texture2D<float4> g_Opaque : register(t1);
Texture2D<float> g_Depth : register(t2);
Texture2D<float> g_OpaqueDepth : register(t3);
RWTexture2D<float> g_Mask : register(u0);

[numthreads(8, 8, 1)]
void CSMain(uint2 p : SV_DispatchThreadID)
{
  g_Mask[p] = ReactiveShare(g_Color[p].rgb, g_Opaque[p].rgb, g_Depth[p] != g_OpaqueDepth[p]);
}
