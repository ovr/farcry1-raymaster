// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: WindTests.cpp
//	Description: Unit tests of the plants in the wind (r_VegetationBending:
//	Wind.h, Shaders/Wind.hlsli, TestHeaders.hlsl's CSWind): the vertex
//	shader's bend from a packed world matrix is Wind::Bend of what went
//	in, for this frame and the one before; a point stays as far from the
//	root as it was, the root and what is under it stay where they are, the
//	higher the farther; and the shear the scene for rays takes in the
//	bend's place is near it in the crown.
//
//////////////////////////////////////////////////////////////////////

#include "TestFramework.h"
#include "GpuHarness.h"
#include "TestMath.h"

#include "Wind.h"

#include "Test_Wind.h"

#include <algorithm>
#include <cmath>
#include <vector>

using namespace XrTest;

namespace
{
  struct SWindCase
  {
    SVec3 v;
    Wind::SWind w;
  };

  SVec3 Bent(SVec3 v, const float vWaves[2], float fBending)
  {
    const float In[3] = { v.x, v.y, v.z };
    float Out[3];
    Wind::Bend(In, vWaves, fBending, Out);
    return { Out[0], Out[1], Out[2] };
  }

  //! CSWind of each case: [2i] the point bent, [2i + 1] in the frame before, from the case's packed world matrix.
  std::vector<SVec3> RunWind(const std::vector<SWindCase> &In)
  {
    SDispatch d;
    d.Shader = XR_BYTECODE(Test_Wind);
    d.Test.nTest[0] = (uint32)In.size();
    d.nGroups[0] = Groups64(In.size());
    for (const SWindCase &c : In)
    {
      float m[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
      Wind::Pack(m, c.w);
      Push(d.In, c.v, 0);
      for (int r = 0; r < 4; r++)
        PushWords(d.In, Bits(m[r * 4]), Bits(m[r * 4 + 1]), Bits(m[r * 4 + 2]), Bits(m[r * 4 + 3]));
    }
    d.nOut = 2 * In.size();
    const std::vector<uint32> Out = Gpu().Run(d);
    std::vector<SVec3> R;
    for (size_t i = 0; i < 2 * In.size(); i++)
      R.push_back(Vec(Out, i));
    return R;
  }

  //! Points of a palm 12 m high and of a bush of 1.5 m, in winds from a breeze to a storm.
  std::vector<SWindCase> Cases()
  {
    std::vector<SWindCase> R;
    CRandom Rnd(1);
    for (int i = 0; i < 512; i++)
    {
      SWindCase c;
      const float fTop = i & 1 ? 12.0f : 1.5f;
      c.v = { Rnd.Range(-3, 3), Rnd.Range(-3, 3), Rnd.Range(0.01f, 1) * fTop };
      c.w.fBending = 0.4f / fTop;
      for (int k = 0; k < 2; k++)
      {
        c.w.vNow[k] = Rnd.Range(-0.3f, 0.3f);
        c.w.vBefore[k] = c.w.vNow[k] + Rnd.Range(-0.02f, 0.02f);
      }
      R.push_back(c);
    }
    return R;
  }
}

XR_TEST(Wind_ShaderBend)
{
  const std::vector<SWindCase> In = Cases();
  const std::vector<SVec3> Out = RunWind(In);
  float fNow = 0, fBefore = 0, fMoved = 0;
  for (size_t i = 0; i < In.size(); i++)
  {
    const SVec3 a = Bent(In[i].v, In[i].w.vNow, In[i].w.fBending);
    fNow = std::max(fNow, Distance(Out[2 * i], a));
    fBefore = std::max(fBefore, Distance(Out[2 * i + 1], Bent(In[i].v, In[i].w.vBefore, In[i].w.fBending)));
    fMoved = std::max(fMoved, Distance(a, In[i].v));
  }
  CHECK(fNow <= 1e-4f);
  CHECK(fBefore <= 1e-3f);     // half floats
  CHECK(fMoved >= 0.5f);
}

XR_TEST(Wind_Shape)
{
  for (const SWindCase &c : Cases())
  {
    const SVec3 a = Bent(c.v, c.w.vNow, c.w.fBending);
    CHECK(std::abs(Length(a) - Length(c.v)) <= 1e-4f * Length(c.v) + 1e-5f);
  }
  const float w[2] = { 0.2f, -0.1f };
  float fLast = 0;
  for (float z : { 1.0f, 3.0f, 6.0f, 12.0f })
  {
    const float d = Distance(Bent({ 0, 0, z }, w, 0.03f), { 0, 0, z });
    CHECK(d >= 2 * fLast);
    fLast = d;
  }
  CHECK(Distance(Bent({ 0.3f, 0.1f, 0 }, w, 0.03f), { 0.3f, 0.1f, 0 }) <= 1e-6f);
  CHECK(Distance(Bent({ 0.3f, 0.1f, -1 }, w, 0.03f), { 0.3f, 0.1f, -1 }) <= 1e-6f);
}

XR_TEST(Wind_RayShear)
{
  // A palm 12 m high in the winds of the levels: its crown (the top third) of the scene for rays where the picture's is.
  Wind::SWind w;
  w.fBending = 0.03f;
  for (float fWave : { -0.1f, 0.05f, 0.1f })
  {
    w.vNow[0] = fWave;
    w.vNow[1] = 0.5f * fWave;
    float vShear[2];
    Wind::Shear(w, 12, vShear);
    for (float x : { -2.0f, 0.0f, 2.0f })
      for (float z : { 8.0f, 9.6f, 12.0f })
      {
        const SVec3 v = { x, 0.5f * x, z }, a = Bent(v, w.vNow, w.fBending), b = { v.x + vShear[0] * z, v.y + vShear[1] * z, z };
        CHECK(Distance(a, b) <= 0.35f * Distance(a, v) + 0.02f);
      }
  }
  float m[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
  CHECK(!Wind::IsPacked(m));
  Wind::Pack(m, w);
  CHECK(Wind::IsPacked(m));
}
