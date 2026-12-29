// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: MotionTests.cpp
//	Description: Unit tests of where the engine's objects were a frame ago
//	(MeshPoses.h): a thing that moves among others of its mesh that stand,
//	a car's four wheels, a turn in place, a teleport, a thing new or gone.
//
//////////////////////////////////////////////////////////////////////

#include "TestFramework.h"

#include "../MeshPoses.h"

#include <cmath>

using namespace XrTest;

namespace
{
CMeshPoses::SPose At(float x, float y, float fYaw = 0)
{
  const float c = std::cos(fYaw), s = std::sin(fYaw);
  return { { c, s, 0, 0, -s, c, 0, 0, 0, 0, 1, 0, x, y, 2, 1 } };
}

bool Was(const CMeshPoses &Poses, const void *pMesh, const CMeshPoses::SPose &Now, const CMeshPoses::SPose &Before)
{
  const float *p = Poses.Before(pMesh, Now.m);
  return p && !memcmp(p, Before.m, sizeof(Before.m));
}
}

XR_TEST(Motion_MeshPoses)
{
  const int nBarrel = 0, nWheel = 0, nDoor = 0;
  const void *pBarrel = &nBarrel, *pWheel = &nWheel, *pDoor = &nDoor;
  CMeshPoses p;
  // The first frame: nothing was before.
  p.Add(pBarrel, At(0, 0).m);
  p.Add(pBarrel, At(1, 0).m);
  CHECK(!p.Before(pBarrel, At(0, 0).m));
  for (int i = 0; i < 4; i++)
    p.Add(pWheel, At(10 + 3.0f * (i & 1), 2.0f * (i >> 1)).m);
  p.Add(pDoor, At(20, 0, 0).m);

  // One barrel rolls towards the other; the car goes 1 m, more than half way to nothing of its own; the door turns.
  p.NextFrame();
  p.Add(pBarrel, At(0.8f, 0).m);
  p.Add(pBarrel, At(1, 0).m);
  p.Add(pBarrel, At(1, 0).m);
  for (int i = 0; i < 4; i++)
    p.Add(pWheel, At(11 + 3.0f * (i & 1), 2.0f * (i >> 1)).m);
  p.Add(pDoor, At(20, 0, 0.1f).m);
  CHECK(Was(p, pBarrel, At(0.8f, 0), At(0, 0)));
  CHECK(!p.Before(pBarrel, At(1, 0).m));
  for (int i = 0; i < 4; i++)
    CHECK(Was(p, pWheel, At(11 + 3.0f * (i & 1), 2.0f * (i >> 1)), At(10 + 3.0f * (i & 1), 2.0f * (i >> 1))));
  CHECK(Was(p, pDoor, At(20, 0, 0.1f), At(20, 0, 0)));

  // A teleport is no motion; the barrel now standing has none; one out of sight for a frame starts anew.
  p.NextFrame();
  p.Add(pBarrel, At(0.8f, 0).m);
  p.Add(pDoor, At(30, 0, 0.1f).m);
  CHECK(!p.Before(pBarrel, At(0.8f, 0).m));
  CHECK(!p.Before(pDoor, At(30, 0, 0.1f).m));
  p.NextFrame();
  p.Add(pWheel, At(12, 0).m);
  CHECK(!p.Before(pWheel, At(12, 0).m));
}
