// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: Reactive.hlsli
//	Description: How reactive a pixel is for an upscaler (AMD FSR 3.1's
//	reactive mask, d3d12_UpscaleReactive): how much of its colour the
//	blended surfaces (smoke, fire, flashes) are, which write no motion of
//	their own. Without bindings: the unit tests include it too.
//
//////////////////////////////////////////////////////////////////////

#ifndef XRENDERD3D12_REACTIVE_HLSLI
#define XRENDERD3D12_REACTIVE_HLSLI

//! AMD's advice: never fully reactive.
static const float REACTIVE_MOST = 0.9;

//! The share of the colour that changed over the opaque scene, whatever the exposure; none where the depth moved: the
//! water, which writes its own motion.
float ReactiveShare(float3 vColor, float3 vOpaque, bool bDepthMoved)
{
  const float3 d = abs(vColor - vOpaque), m = max(vColor, vOpaque);
  const float fMost = max(m.r, max(m.g, m.b));
  return bDepthMoved || fMost <= 0 ? 0 : min(max(d.r, max(d.g, d.b)) / fMost, REACTIVE_MOST);
}

#endif
