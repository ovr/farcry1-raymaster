// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: BlendOrder.h
//	Description: Which distance orders a blended part far to near
//	(d3d12_BlendSortObject): its object's origin's, as the original, or
//	its own centre's. Unit tests: SpriteOrderTests.cpp.
//
//////////////////////////////////////////////////////////////////////

#ifndef XRENDERD3D12_BLENDORDER_H
#define XRENDERD3D12_BLENDORDER_H

#include <algorithm>

namespace BlendOrder
{
//! The object's origin (0, 0, 0 in its own space) lies within its vertices' box (vMin, vMax, in that space) grown by half
//! the box's diagonal: not so for world space vertices, their object at the level's origin. A box never set (zeros, or
//! min above max) cannot tell the two apart: false, the part's own centre is right for both.
inline bool OriginByBox(const float vMin[3], const float vMax[3])
{
  float fOut2 = 0, fDiag2 = 0;
  for (int i = 0; i < 3; i++)
  {
    if (vMin[i] > vMax[i])
      return false;
    const float d = std::max({ vMin[i], -vMax[i], 0.0f });
    fOut2 += d * d;
    fDiag2 += (vMax[i] - vMin[i]) * (vMax[i] - vMin[i]);
  }
  return fDiag2 > 0 && fOut2 <= fDiag2 * 0.25f;
}
}

#endif
