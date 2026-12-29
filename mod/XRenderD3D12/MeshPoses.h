// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: MeshPoses.h
//	Description: Where the engine's temporary objects were a frame ago, for
//	their motion vectors: it hands out new ones every frame and does not
//	say whose they are, so a car, a boat, a door or a gun in a hand is
//	found again by its mesh, at the nearest place it was drawn at in the
//	frame before. Unit tests: MotionTests.cpp.
//
//////////////////////////////////////////////////////////////////////

#ifndef XRENDERD3D12_MESHPOSES_H
#define XRENDERD3D12_MESHPOSES_H

#include <algorithm>
#include <cstring>
#include <iterator>
#include <unordered_map>
#include <vector>

class CMeshPoses
{
public:
  //! From a frame to the next a thing moves by less than 5 m (300 m/s at 60 frames a second); further it is another one.
  static constexpr float FARTHEST = 5;

  struct SPose
  {
    float m[16];

    bool operator==(const SPose &p) const { return m[12] == p.m[12] && !memcmp(m, p.m, sizeof(m)); }
  };

  void NextFrame()
  {
    for (auto it = m_Meshes.begin(); it != m_Meshes.end();)
    {
      SPoses &p = it->second;
      p.Before.swap(p.Now);
      p.Now.clear();
      it = p.Before.empty() ? m_Meshes.erase(it) : std::next(it);
    }
  }

  //! The mesh is drawn in this frame with the world matrix m (row vectors: the place in 12..14).
  void Add(const void *pMesh, const float m[16])
  {
    SPose p;
    memcpy(p.m, m, sizeof(p.m));
    std::vector<SPose> &Now = m_Meshes[pMesh].Now;
    if (std::find(Now.begin(), Now.end(), p) == Now.end())
      Now.push_back(p);
  }

  //! The matrix a frame ago of the mesh drawn now with m, once the frame's are all added: nullptr where it stood still,
  //! was not drawn or cannot be the same thing.
  const float *Before(const void *pMesh, const float m[16]) const
  {
    const auto it = m_Meshes.find(pMesh);
    if (it == m_Meshes.end())
      return nullptr;
    const SPoses &All = it->second;
    SPose Now;
    memcpy(Now.m, m, sizeof(Now.m));
    if (std::find(All.Before.begin(), All.Before.end(), Now) != All.Before.end())
      return nullptr;
    const SPose *pBest = nullptr;
    float fBest = 0;
    for (const SPose &p : All.Before)
    {
      float fMove = 0, fTurn = 0;
      for (int i = 0; i < 16; i++)
        (i < 12 ? fTurn : fMove) += (p.m[i] - m[i]) * (p.m[i] - m[i]);
      if (fMove >= FARTHEST * FARTHEST || (pBest && fMove + fTurn >= fBest))
        continue;
      // One that still stands there is another thing.
      if (std::find(All.Now.begin(), All.Now.end(), p) != All.Now.end())
        continue;
      pBest = &p;
      fBest = fMove + fTurn;
    }
    return pBest ? pBest->m : nullptr;
  }

private:
  struct SPoses
  {
    std::vector<SPose> Now, Before;
  };
  std::unordered_map<const void *, SPoses> m_Meshes;
};

#endif
