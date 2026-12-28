// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: ShadowTintTests.cpp
//	Description: Unit tests of the light left in the sun's shadow
//	(ShadowTint.h). Why: it was the mean of the shadows in view of one
//	frame, so every sharp shadow jumped when a caster came into view, and
//	a new level began with the last level's.
//
//////////////////////////////////////////////////////////////////////

#include "TestFramework.h"
#include "ShadowTint.h"

#include <cmath>

namespace
{
  bool Near(float a, float b) { return std::fabs(a - b) < 1e-3f; }
}

XR_TEST(ShadowTint_FollowsSmoothly)
{
  CShadowTint t;
  CHECK(!t.IsSeen() && Near(t.Value()[0], 0.5f));
  // A level's first shadows at once.
  t.Add(0.4f, 0.4f, 0.4f);
  t.EndFrame(0.02f, false);
  CHECK(t.IsSeen() && Near(t.Value()[0], 0.4f));
  // A darker caster comes into view: the mean goes to 0.3, the frame's step stays under 1 % of the light.
  t.Add(0.4f, 0.4f, 0.4f);
  t.Add(0.2f, 0.2f, 0.2f);
  t.EndFrame(0.02f, false);
  CHECK(t.Value()[0] < 0.4f && t.Value()[0] > 0.39f);
  CHECK(t.Last() == 2);
  // It gets there: 5 time constants later.
  for (int i = 0; i < 175; i++)
  {
    t.Add(0.3f, 0.3f, 0.3f);
    t.EndFrame(0.02f, false);
  }
  CHECK(std::fabs(t.Value()[0] - 0.3f) < 2e-3f);
  // No shadow in view: kept. A paused game: kept.
  const float fKept = t.Value()[0];
  t.EndFrame(10, false);
  t.Add(0.5f, 0.5f, 0.5f);
  t.EndFrame(0, false);
  CHECK(t.Value()[0] == fKept);
}

XR_TEST(ShadowTint_CutLevelAndFading)
{
  CShadowTint t;
  t.Add(0.2f, 0.3f, 0.4f);
  t.EndFrame(0.02f, false);
  // Another shot: at once.
  t.Add(0.5f, 0.4f, 0.3f);
  t.EndFrame(0.02f, true);
  CHECK(Near(t.Value()[0], 0.5f) && Near(t.Value()[1], 0.4f) && Near(t.Value()[2], 0.3f));
  // A shadow the engine fades out (0.9, the wreck's on Carrier) does not wash out the others; its hue stays.
  t.Reset();
  CHECK(!t.IsSeen() && Near(t.Value()[2], 0.5f));
  t.Add(0.9f, 0.9f, 0.45f);
  t.EndFrame(0.02f, false);
  CHECK(Near(t.Value()[0], 0.6f) && Near(t.Value()[2], 0.3f));
}
