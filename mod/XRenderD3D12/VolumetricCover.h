// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: VolumetricCover.h
//	Description: Where the blended list copies its scene for
//	d3d12_VolumetricLightCover: only the draws by the camera that end the
//	list may come after it. Unit tests: VolumetricTests.cpp.
//
//////////////////////////////////////////////////////////////////////

#ifndef XRENDERD3D12_VOLUMETRICCOVER_H
#define XRENDERD3D12_VOLUMETRICCOVER_H

#include <span>

namespace VolumetricCover
{
//! A blended item nearer than this (m) covers the air behind it. The air in front of it scatters next to nothing; a cut
//! scene's fade carries its black gradient a metre or two before the camera.
constexpr float DISTANCE = 2.0f;

enum class EItem
{
  Over,     //!< over the scene (a flare, a screen quad or effect): it covers the air's light as it does the scene
  Covers,   //!< by the camera: it covers the air behind it
  Behind,   //!< the rest: the air before it still scatters its light
};

//! nScreenRank: Scene.h's ScreenElementRank; an item of the engine's last list without one (a fog pass) is of the scene.
//! bShowsBehind: the water and what shows a copy of the scene. fDistance: the part's own, not its object's origin's,
//! which a large building may have by the camera with the part far off.
inline EItem Classify(int nScreenRank, bool bShowsBehind, float fDistance)
{
  if (nScreenRank > 0)
    return EItem::Over;
  return !bShowsBehind && fDistance < DISTANCE ? EItem::Covers : EItem::Behind;
}

//! The first item of the run of covering items that ends the list (those over the scene are skipped); -1: none. A
//! covering item followed by the water or by farther items would make them darken the air's light too.
template <class TItem, class FClass>
int Start(std::span<const TItem> Items, FClass ClassOf)
{
  int nStart = -1;
  for (int i = (int)Items.size() - 1; i >= 0; i--)
  {
    const EItem eItem = ClassOf(Items[i]);
    if (eItem == EItem::Behind)
      break;
    if (eItem == EItem::Covers)
      nStart = i;
  }
  return nStart;
}
}

#endif
