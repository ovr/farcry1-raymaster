// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: BloomLevels.h
//	Description: How many levels the bloom (d3d12_Bloom, Hdr.cpp) has at a
//	height of the frame: each doubles the halo's width in pixels, so that
//	it is as wide on the screen at every resolution, as at 3840 x 2160.
//
//////////////////////////////////////////////////////////////////////

#ifndef XRENDERD3D12_BLOOMLEVELS_H
#define XRENDERD3D12_BLOOMLEVELS_H

#include <algorithm>
#include <cmath>

struct SBloomLevels
{
  int nLevels = 1;        //!< each half the size of the one before, the first half the frame's
  float fLast = 1;        //!< the last one's weight (the others' 1): between two doublings of the height
  float fSum = 1;         //!< the weights' sum

  static SBloomLevels Make(int nHeight)
  {
    constexpr float LEVELS = 6, ROWS = 2160;    // the bloom was tuned with these
    const float f = std::clamp(LEVELS + log2f((float)std::max(nHeight, 1) / ROWS), 1.0f, 8.0f);
    SBloomLevels b;
    b.nLevels = (int)ceilf(f);
    b.fLast = f - (b.nLevels - 1);
    b.fSum = f;
    return b;
  }
};

#endif
