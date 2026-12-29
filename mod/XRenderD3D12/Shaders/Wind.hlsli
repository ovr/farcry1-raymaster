// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: Wind.hlsli
//	Description: The plants in the wind (r_VegetationBending, Wind.h), bent
//	as the game's own vertex shaders do. Without bindings: the unit tests
//	(Tests/Shaders/TestHeaders.hlsl) include it too.
//
//////////////////////////////////////////////////////////////////////

#ifndef XRENDERD3D12_WIND_HLSLI
#define XRENDERD3D12_WIND_HLSLI

struct SWind
{
  float2 vNow;      //!< the waves' values along the object's x and y
  float2 vBefore;   //!< in the frame before
  float fBending;   //!< 0: no wind
};

//! A draw's wind from the fourth column of its mWorld (Wind.h's Pack).
SWind WindOf(float4x4 mWorld)
{
  SWind w;
  const uint n = asuint(mWorld[3][3]);
  w.vNow = float2(mWorld[0][3], mWorld[1][3]);
  w.vBefore = float2(f16tof32(n), f16tof32(n >> 16));
  w.fBending = mWorld[2][3];
  return w;
}

//! The point v of a plant (its own space, the root at 0) bent sideways the more the higher it is, as far from the root
//! as it was. Precise: the depth prepass and the colour pass must meet at the same depth.
float3 WindBend(float3 v, float2 vWaves, float fBending)
{
  precise float f = max(v.z, 0) * fBending + 1;
  f = f * f;
  f = f * f - 1;
  precise float3 b = float3(v.xy + vWaves * f, v.z);
  precise float3 r = b * sqrt(dot(v, v) / max(dot(b, b), 1e-12));
  return r;
}

#endif
