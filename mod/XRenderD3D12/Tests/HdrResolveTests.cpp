// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: HdrResolveTests.cpp
//	Description: Unit tests of the HDR resolve's parts outside the tone maps: the bloom's levels
//	by the frame's height (BloomLevels.h) and the dither of its 8 bits (Shaders/Dither.hlsli, d3d12_Dither).
//
//////////////////////////////////////////////////////////////////////

#include "TestFramework.h"
#include "GpuHarness.h"
#include "TestMath.h"
#include "BloomLevels.h"

#include "Test_Dither.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

using namespace XrTest;

// Why: the halo's width was counted in pixels: at 3840 x 2160 half as wide on the screen as at 1920 x 1080.
XR_TEST(HdrBloom_LevelsByHeight)
{
  const SBloomLevels Full = SBloomLevels::Make(2160), Half = SBloomLevels::Make(1080);
  CHECK(Full.nLevels == 6 && Full.fLast == 1 && Full.fSum == 6);
  CHECK(Half.nLevels == 5 && Half.fLast == 1 && Half.fSum == 5);
  float fBefore = 0;
  for (int h = 1; h <= 8640; h++)
  {
    const SBloomLevels b = SBloomLevels::Make(h);
    CHECK_MSG(b.nLevels >= 1 && b.nLevels <= 8 && b.fLast > 0 && b.fLast <= 1, "height " + std::to_string(h));
    CHECK_NEAR(b.nLevels - 1 + b.fLast, b.fSum, 1e-5);
    // No step from one height to the next.
    CHECK_MSG(h == 1 || (b.fSum >= fBefore && b.fSum - fBefore < 1.5f / h + 1e-4f), "a step at height " + std::to_string(h));
    fBefore = b.fSum;
  }
}

// Why: a smooth sky had steps of one level of the 8 bits. Dithered, a value between two levels becomes both in its
// proportion (its mean over a few pixels the value), and a value that is a level stays (no noise on flat colours).
XR_TEST(HdrDither_Mean)
{
  constexpr int N = 64;
  SDispatch d;
  d.Shader = XR_BYTECODE(Test_Dither);
  d.Test.nTest[0] = N * N;
  d.nGroups[0] = Groups64(N * N);
  Push(d.In, 0, 0, 0, 0);
  d.nOut = N * N;
  const std::vector<uint32> Out = Gpu().Run(d);
  for (const double fValue : { 40.0, 40.1, 40.25, 40.5, 40.75, 40.9, 0.0, 255.0 })
  {
    double fWorst = 0;
    for (int by = 0; by < N; by += 16)
    {
      for (int bx = 0; bx < N; bx += 16)
      {
        double fSum = 0;
        for (int i = 0; i < 256; i++)
        {
          const float f = At(Out, (size_t)(by + i / 16) * N + bx + i % 16, 0);
          CHECK(fabsf(f) < 0.5f / 255);
          fSum += std::clamp(std::floor(fValue + f * 255 + 0.5), 0.0, 255.0);
        }
        fWorst = std::max(fWorst, std::fabs(fSum / 256 - fValue));
      }
    }
    CHECK_MSG(fWorst < (fValue == std::floor(fValue) ? 1e-9 : 0.04), std::to_string(fValue) + ": the mean of 16 x 16 pixels off by " + std::to_string(fWorst));
  }
}
