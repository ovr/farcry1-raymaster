// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: FogVolume.h
//	Description: The fog of a fog volume over a point under its layer
//	seen from above (General.hlsl's FogVolumeAlpha; this is its CPU
//	mirror for the tests), and the water volumes whose water takes the
//	material's colour (d3d12_WaterVolumeColor, Water.cpp's
//	SetupWaterDraw).
//
//	The engine gives each volume a layer (its top, fFogLayerZ) and a fog
//	distance d; the fog passes take a density of ln 100 / (2 d) per
//	metre, 99 % at twice d. Seen from above, the fog of a point fDepth
//	under the layer grows by a gate, from nothing at the layer to all of
//	it 5 m down (sooner the nearer the camera is to the layer), times the
//	fog of the point's depth along the view axis. A dense volume hides
//	its floor within centimetres of its surface, though: Training's
//	bunker pool (d 0.1 m, 23 per metre) showed its tiles through a fog
//	of 0.4 of the volume's colour a metre down, where the original's
//	water is murky. With d3d12_FogVolumeDepth the floor seen through a
//	water volume's surface has at least the fog of its depth under it, and
//	the water, not the fog pass, adds the rest (ThroughWater).
//
//	The original's WaterVolume and WaterVolumeBumpReflCM ("using difuse
//	component for color") draw the scene behind the water times the
//	material's diffuse colour (their refraction pass
//	CGRCIndoorWater_final, WaterColor = DiffuseColor; doubled in its HDR
//	mode, and the game ships with r_HDRRendering 0): the bunker pool's
//	(0.34, 0.36, 0.27) a murky green over its fog.
//
//////////////////////////////////////////////////////////////////////

#pragma once

#include <algorithm>
#include <cmath>
#include <string_view>

namespace FogVolume
{
//! The fog passes' density per metre of a volume with the fog distance fMaxFogDist (m).
inline float Density(float fMaxFogDist)
{
  return logf(100.0f) / (2 * std::max(fMaxFogDist, 0.01f));
}

//! The fog pass's fog from above (fCamera > 0) over a point fDepth under the layer, fViewDepth from the camera along the
//! view axis (Common.hlsli's FogVolumeGate).
inline float Alpha(float fCamera, float fDepth, float fViewDepth, float fDensity)
{
  if (fDepth <= 0)
    return 0;
  const float fGate = 1 - powf(1 - std::clamp(fDepth / 5, 0.0f, 1.0f), 3 + (1.6f - 3) * std::clamp(fCamera / 5, 0.0f, 1.0f));
  return fGate * (1 - expf(-fViewDepth * fDensity));
}

//! What the water's surface lays over the scene behind it, where the fog pass laid fGated over a floor fDepth under the
//! surface: the two together the fog of that depth when it is more.
inline float ThroughWater(float fGated, float fDepth, float fDensity)
{
  const float fDeep = 1 - expf(-std::max(fDepth, 0.0f) * fDensity);
  return std::clamp((fDeep - fGated) / std::max(1 - fGated, 1e-4f), 0.0f, 1.0f);
}

//! The floor's fog seen through the water (bThroughWater) or on dry ground under the layer.
inline float Total(float fCamera, float fDepth, float fViewDepth, float fDensity, bool bThroughWater)
{
  const float a = Alpha(fCamera, fDepth, fViewDepth, fDensity);
  return bThroughWater ? 1 - (1 - a) * (1 - ThroughWater(a, fDepth, fDensity)) : a;
}

//! The fog volume a water volume's surface fills: the engine gives the surface none, and several pools may share a
//! layer's height (Training's bunker pool and its cave's). Of the volumes at the surface's height, the one with an
//! object of this frame nearest to the surface's box across (CScene::WaterFogVolume).
class CWaterVolumePick
{
public:
  //! The surface's box in its object's space and the object's matrix (row vectors, its translation at 12 to 14). The
  //! surface is flat: the middle of the box is its height.
  CWaterVolumePick(const float vMin[3], const float vMax[3], const float m[16])
  {
    float vMid[3];
    for (int i = 0; i < 3; i++)
    {
      vMid[i] = m[12 + i];
      float fHalf = 0;
      for (int k = 0; k < 3; k++)
      {
        vMid[i] += (vMin[k] + vMax[k]) / 2 * m[4 * k + i];
        fHalf += (vMax[k] - vMin[k]) / 2 * std::fabs(m[4 * k + i]);
      }
      if (i < 2)
      {
        m_fMin[i] = vMid[i] - fHalf;
        m_fMax[i] = vMid[i] + fHalf;
      }
    }
    m_fSurfaceZ = vMid[2];
  }
  //! An object in the volume nFog (its layer fLayerZ) at x, y.
  void Add(int nFog, float fLayerZ, bool bCaustics, float x, float y)
  {
    if (nFog <= 0 || bCaustics || std::fabs(fLayerZ - m_fSurfaceZ) > 0.25f)
      return;
    const float dx = std::max({ m_fMin[0] - x, 0.0f, x - m_fMax[0] }), dy = std::max({ m_fMin[1] - y, 0.0f, y - m_fMax[1] });
    const float d = dx * dx + dy * dy;
    if (!m_nBest || d < m_fBest)
    {
      m_nBest = nFog;
      m_fBest = d;
    }
  }
  //! 0: none.
  int Best() const { return m_nBest; }

private:
  float m_fMin[2], m_fMax[2], m_fSurfaceZ;
  int m_nBest = 0;
  float m_fBest = 0;
};

//! The water volume templates (lower case) whose water is the scene behind times the material's diffuse colour.
inline bool TintsWater(std::string_view Template)
{
  return Template.starts_with("watervolume");
}
} // namespace FogVolume
