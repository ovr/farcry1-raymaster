// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: ReactiveTests.cpp
//	Description: Unit tests of the upscaler's reactive mask
//	(d3d12_UpscaleReactive, Reactive.hlsli, TestHeaders.hlsl's CSReactive):
//	none where nothing was drawn over the scene or the water was, smoke of
//	an alpha about that alpha, the same at any exposure, a flash over the
//	dark the most it gives (0.9).
//
//////////////////////////////////////////////////////////////////////

#include "TestFramework.h"
#include "GpuHarness.h"
#include "TestMath.h"

#include "Test_Reactive.h"

#include <vector>

using namespace XrTest;

XR_TEST(Upscale_ReactiveShare)
{
  struct SCase
  {
    SVec3 vNow, vBefore;
    bool bDepthMoved;
    float fLeast, fMost;
  };
  const SVec3 a = { 0.4f, 0.3f, 0.2f }, vSmoke = { 0.8f, 0.8f, 0.8f }, vMixed = a * 0.7f + vSmoke * 0.3f;
  const std::vector<SCase> Cases =
  {
    { a, a, false, 0, 0 },
    { vMixed, a, true, 0, 0 },
    { vMixed, a, false, 0.25f, 0.4f },
    { vMixed * 100, a * 100, false, 0.25f, 0.4f },
    { vMixed * 0.01f, a * 0.01f, false, 0.25f, 0.4f },
    { { 5, 4, 1 }, { 0, 0, 0 }, false, 0.899f, 0.901f },
    { { 0, 0, 0 }, { 0, 0, 0 }, false, 0, 0 },
    { a * 0.2f, a, false, 0.75f, 0.85f },
  };
  SDispatch d;
  d.Shader = XR_BYTECODE(Test_Reactive);
  d.Test.nTest[0] = (uint32)Cases.size();
  d.nGroups[0] = Groups64(Cases.size());
  for (const SCase &c : Cases)
  {
    Push(d.In, c.vNow, c.bDepthMoved ? 1.0f : 0.0f);
    Push(d.In, c.vBefore, 0);
  }
  d.nOut = Cases.size();
  const std::vector<uint32> Out = Gpu().Run(d);
  for (size_t i = 0; i < Cases.size(); i++)
  {
    const float f = At(Out, i, 0);
    CHECK_MSG(f >= Cases[i].fLeast && f <= Cases[i].fMost, "case " + std::to_string(i) + ": " + std::to_string(f));
  }
}
