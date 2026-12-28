// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: ShadowTint.h
//	Description: The light left in the sun's shadow (SFrameConstants::
//	vShadowTint) and the ambient share of a baked light (d3d12_AO): the
//	mean colour of the engine's terrain shadows in view, followed over
//	time. The mean of one frame jumped with each caster that came into
//	view, all sharp shadows with it, and stayed from the level before.
//	Unit tests: ShadowTintTests.cpp.
//
//////////////////////////////////////////////////////////////////////

#ifndef XRENDERD3D12_SHADOWTINT_H
#define XRENDERD3D12_SHADOWTINT_H

#include <algorithm>
#include <cmath>

class CShadowTint
{
public:
  static constexpr float START = 0.5f;     //!< before a level's first shadow
  static constexpr float BRIGHTEST = 0.6f; //!< a shadow the engine fades out nears white: it says nothing of the others
  static constexpr float SECONDS = 0.7f;   //!< the time constant of the approach

  void Reset() { *this = {}; }

  //! One of the frame's shadows.
  void Add(float r, float g, float b)
  {
    const float fMost = std::max({ r, g, b, 1e-6f }), fScale = std::min(1.0f, BRIGHTEST / fMost);
    const float c[3] = { r, g, b };
    for (int i = 0; i < 3; i++)
      m_Sum[i] += std::max(c[i], 0.0f) * fScale;
    m_nSum++;
  }

  //! After the frame's shadows, fStep seconds after the frame before; at once with the level's first ones and at a cut.
  //! A frame without any keeps the value.
  void EndFrame(float fStep, bool bCut)
  {
    m_nLast = m_nSum;
    if (m_nSum)
    {
      const float k = bCut || !m_bSeen ? 1.0f : 1 - std::exp(-std::max(fStep, 0.0f) / SECONDS);
      for (int i = 0; i < 3; i++)
        m_Value[i] += (m_Sum[i] / m_nSum - m_Value[i]) * k;
      m_bSeen = true;
    }
    m_Sum[0] = m_Sum[1] = m_Sum[2] = 0;
    m_nSum = 0;
  }

  const float (&Value() const)[3] { return m_Value; }
  bool IsSeen() const { return m_bSeen; }
  int Last() const { return m_nLast; }

private:
  float m_Value[3] = { START, START, START };
  float m_Sum[3] = {};
  int m_nSum = 0, m_nLast = 0;
  bool m_bSeen = false;
};

#endif
