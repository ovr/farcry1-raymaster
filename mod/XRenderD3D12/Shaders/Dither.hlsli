// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: Dither.hlsli
//	Description: The noise added to a colour before it is rounded to 8 bits
//	(Hdr.hlsl), against bands in smooth skies and fog. Without bindings:
//	the unit tests (Tests/Shaders/TestHeaders.hlsl) include it too.
//
//////////////////////////////////////////////////////////////////////

#ifndef XRENDERD3D12_DITHER_HLSLI
#define XRENDERD3D12_DITHER_HLSLI

//! Between -0.5 and 0.5 of an 8-bit step, by the pixel (interleaved gradient noise, Jimenez 2014): a value the 8 bits
//! hold stays as it is, one between two of them becomes either by its distance. The same in every frame: no shimmer.
float Dither8(float2 vPixel)
{
  const float f = frac(52.9829189 * frac(dot(floor(vPixel), float2(0.06711056, 0.00583715))));
  return (f - 0.5) * (0.998 / 255);
}

#endif
