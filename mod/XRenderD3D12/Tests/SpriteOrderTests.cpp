// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: SpriteOrderTests.cpp
//	Description: Unit tests of the order of the scene's sprites
//	(SpriteOrder.h, d3d12_SpriteSort): back to front by the distance of
//	the centre of each one's vertices, those at the same distance as the
//	engine gave them; off, as the engine gave them. The case of Volcano's
//	lava: smoke and heat haze of two emitters given one emitter after the
//	other come out one after the other by their distance. The blended
//	parts' distance (BlendOrder.h): their object's origin only where it
//	lies by their geometry.
//
//////////////////////////////////////////////////////////////////////

#include "TestFramework.h"
#include "SpriteOrder.h"
#include "BlendOrder.h"

#include <cmath>
#include <vector>

namespace
{
  //! A camera facing quad of half side h about (x, y, z), its vertices 5 floats apart (position, then two more).
  std::vector<float> Quad(float x, float y, float z, float h)
  {
    return { x - h, y, z - h, 0, 0, x + h, y, z - h, 1, 0, x + h, y, z + h, 1, 1, x - h, y, z + h, 0, 1 };
  }
}

XR_TEST(SpriteOrder_CentreDistance)
{
  // The centre of a quad, not a corner; none without vertices.
  const std::vector<float> q = Quad(3, 4, 12, 2.5f);
  CHECK(std::fabs(SpriteOrder::CentreDistance2(q.data(), 4, 5, 0, 0, 0) - 169.0f) < 1e-3f);
  CHECK(std::fabs(SpriteOrder::CentreDistance2(q.data(), 4, 5, 3, 4, 12)) < 1e-6f);
  CHECK(SpriteOrder::CentreDistance2(q.data(), 0, 5, 1, 1, 1) == 0);
  CHECK(SpriteOrder::CentreDistance2(nullptr, 4, 5, 1, 1, 1) == 0);
  // A far one: the sum in doubles (Volcano's world positions are in the hundreds of metres).
  const std::vector<float> f = Quad(513.25f, 1433.5f, 63.25f, 4);
  CHECK(std::fabs(SpriteOrder::CentreDistance2(f.data(), 4, 5, 492.4f, 1378.0f, 63.25f) -
                  (20.85f * 20.85f + 55.5f * 55.5f)) < 0.05f);
}

XR_TEST(SpriteOrder_BackToFront)
{
  // Given emitter by emitter: haze A (60, 50 m), smoke A (55 m), haze B (92, 40 m), smoke B (45 m).
  const std::vector<float> Dist = { 3600, 2500, 3025, 8464, 1600, 2025 };
  std::vector<int> Order;
  SpriteOrder::BackToFront(Dist, true, Order);
  CHECK(Order == std::vector<int>({ 3, 0, 2, 1, 5, 4 }));
  // Off: as given.
  SpriteOrder::BackToFront(Dist, false, Order);
  CHECK(Order == std::vector<int>({ 0, 1, 2, 3, 4, 5 }));
  // The same distance: as given (a burst of new particles at one point keeps the engine's order).
  const std::vector<float> Same = { 4, 9, 4, 9, 4 };
  SpriteOrder::BackToFront(Same, true, Order);
  CHECK(Order == std::vector<int>({ 1, 3, 0, 2, 4 }));
  // None.
  SpriteOrder::BackToFront({}, true, Order);
  CHECK(Order.empty());
}

// Why: all particles were one block before the blended objects (a far pane of glass drawn over the smoke before it), and
// before the water once a plant under it was in the list (the sea drawn over a smoke in front of it).
XR_TEST(SpriteOrder_AmongObjects)
{
  // Smoke at 60, 40, 20 and 5 m, bubbles under the sea at 50 and 10 m.
  const std::vector<float> Dist2 = { 3600, 2500, 1600, 400, 100, 25 };
  const std::vector<char> Past = { 0, 1, 0, 0, 1, 0 };
  std::vector<int> Order;
  SpriteOrder::BackToFront(Dist2, true, Order);
  const int nPast = SpriteOrder::PastFirst(Past, Order);
  CHECK(nPast == 2);
  CHECK(Order == std::vector<int>({ 1, 4, 0, 2, 3, 5 }));
  // A plant under the sea at 30 m: the bubble at 50 m before it, never a smoke.
  CHECK(SpriteOrder::FartherEnd(Dist2, Order, 0, nPast, 30) == 1);
  CHECK(SpriteOrder::FartherEnd(Dist2, Order, 0, nPast, 1) == 2);
  // Panes above it at 45 and 20 m: the smoke at 60 m, then at 40 m; one at the pane's own distance after it.
  int n = SpriteOrder::FartherEnd(Dist2, Order, nPast, 6, 45);
  CHECK(n == 3);
  n = SpriteOrder::FartherEnd(Dist2, Order, n, 6, 20);
  CHECK(n == 4);
  // A farther pane later (another part of the list) takes nothing back.
  CHECK(SpriteOrder::FartherEnd(Dist2, Order, n, 6, 100) == 4);
  CHECK(SpriteOrder::FartherEnd(Dist2, Order, 6, 6, 0) == 6);
}

// Why: a blended part sorted by its object's origin (d3d12_BlendSortObject) took a world space part's (its object at the
// level's origin, hundreds of metres away) for the farthest of all: a near decal drawn first, the smoke behind it over it.
XR_TEST(BlendOrder_OriginByBox)
{
  // A model round its origin, one standing on it, one whose origin is a little off its box (a pivot by its foot).
  const float Round[2][3] = { { -1, -1, -1 }, { 1, 1, 1 } }, Standing[2][3] = { { -2, -2, 0 }, { 2, 2, 5 } },
              Beside[2][3] = { { 0.5f, -1, 0 }, { 2.5f, 1, 2 } };
  CHECK(BlendOrder::OriginByBox(Round[0], Round[1]));
  CHECK(BlendOrder::OriginByBox(Standing[0], Standing[1]));
  CHECK(BlendOrder::OriginByBox(Beside[0], Beside[1]));
  // World space geometry 800 m from the level's origin, a box of 4 m; and one 3 m away from it, half its diagonal 0.87 m.
  const float World[2][3] = { { 798, 598, 18 }, { 802, 602, 22 } }, Near[2][3] = { { 3, 0, 0 }, { 4, 1, 1 } };
  CHECK(!BlendOrder::OriginByBox(World[0], World[1]));
  CHECK(!BlendOrder::OriginByBox(Near[0], Near[1]));
  // A water volume's box, a point where its world space geometry starts (Training's cave pool, 1,163 m from the origin).
  const float Pool[3] = { 459.37f, 1068.29f, 29.16f };
  CHECK(!BlendOrder::OriginByBox(Pool, Pool));
  // No box (a new leaf buffer's zeros, or min 1e6 and max -1e6): it may be world space, so not the origin.
  const float None[3] = { 0, 0, 0 }, Unset[2][3] = { { 1e6f, 1e6f, 1e6f }, { -1e6f, -1e6f, -1e6f } };
  CHECK(!BlendOrder::OriginByBox(None, None));
  CHECK(!BlendOrder::OriginByBox(Unset[0], Unset[1]));
  // A flat one (a quad: the fade's gradient) is a box.
  const float Quad[2][3] = { { 0, -0.5f, -0.25f }, { 0, 0.5f, 0.25f } };
  CHECK(BlendOrder::OriginByBox(Quad[0], Quad[1]));
}
