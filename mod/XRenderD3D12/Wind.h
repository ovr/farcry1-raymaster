// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: Wind.h
//	Description: The plants in the wind (r_VegetationBending): the engine
//	gives a plant's object two waves (CCObject::AddWaves) and how much it
//	bends (m_fBending), and the vertex shader bends it as the game's own
//	ones do (Shaders/Wind.hlsli). Here: the bend for the CPU, its way into
//	a draw's constants and the shear that the scene for rays takes in its
//	place (a BLAS of its own for each plant and frame would cost too much).
//	Unit tests: WindTests.cpp.
//
//////////////////////////////////////////////////////////////////////

#ifndef XRENDERD3D12_WIND_H
#define XRENDERD3D12_WIND_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include <DirectXPackedVector.h>

namespace Wind
{
  struct SWind
  {
    float vNow[2] = {};         //!< the waves' values (EvalWave) along the object's x and y
    float vBefore[2] = {};      //!< in the frame before, for the motion vectors
    float fBending = 0;         //!< how fast the bend grows with the height (1 / m); 0 none
  };

  //! How far a point at the height z of the object goes sideways, in the waves' values.
  inline float Reach(float z, float fBending)
  {
    float f = std::max(z, 0.0f) * fBending + 1;
    f *= f;
    return f * f - 1;
  }

  //! WindBend of Shaders/Wind.hlsli.
  inline void Bend(const float v[3], const float vWaves[2], float fBending, float Out[3])
  {
    const float f = Reach(v[2], fBending);
    const float b[3] = { v[0] + vWaves[0] * f, v[1] + vWaves[1] * f, v[2] };
    const float k = std::sqrt((v[0] * v[0] + v[1] * v[1] + v[2] * v[2]) / std::max(b[0] * b[0] + b[1] * b[1] + b[2] * b[2], 1e-12f));
    for (int i = 0; i < 3; i++)
      Out[i] = b[i] * k;
  }

  //! The bend of a plant fTop high as a shear of its space (x += Out[0] z, y += Out[1] z), exact at 0.8 of its height:
  //! in the crown, whose shadow lies on the plant itself.
  inline void Shear(const SWind &w, float fTop, float Out[2])
  {
    const float z = 0.8f * fTop, k = z > 0 ? Reach(z, w.fBending) / z : 0;
    Out[0] = w.vNow[0] * k;
    Out[1] = w.vNow[1] * k;
  }

  //! Into the fourth column of a draw's mWorld, (0, 0, 0, 1) without wind: every draw uploads it, so the depth prepass
  //! and the shadow maps bend the plants without constants of their own.
  inline void Pack(float mWorld[16], const SWind &w)
  {
    using DirectX::PackedVector::XMConvertFloatToHalf;
    const uint32_t nBefore = XMConvertFloatToHalf(w.vBefore[0]) | (uint32_t)XMConvertFloatToHalf(w.vBefore[1]) << 16;
    mWorld[3] = w.vNow[0];
    mWorld[7] = w.vNow[1];
    mWorld[11] = w.fBending;
    memcpy(&mWorld[15], &nBefore, sizeof(nBefore));
  }

  inline bool IsPacked(const float mWorld[16]) { return mWorld[11] != 0; }
}

#endif
