// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: OceanSight.h
//	Description: Whether the ocean's waves of some frames ago may stay
//	(d3d12_WaterSkipUnseen): the scene hides the whole sea in many views of
//	the land, and its FFTs ran every frame there. Its grid's depth pass
//	counts its samples (an occlusion query, known some frames later); a sea
//	unseen for a while has its waves made only now and then, so that when
//	it comes into view they are a moment old at most until the count is
//	known. Unit tests: OceanTests.cpp.
//
//////////////////////////////////////////////////////////////////////

#ifndef XRENDERD3D12_OCEANSIGHT_H
#define XRENDERD3D12_OCEANSIGHT_H

struct SOceanSight
{
  static constexpr int UNSEEN_FRAMES = 3;     //!< counts of none in a row before a frame's waves are left out
  static constexpr int MAKE_EVERY = 8;        //!< the frames the waves stay then

  int nUnseen = 0;
  int nMade = -1;                             //!< the frame that made them last, -1 none

  //! Once a frame, bUnseen: the frame whose count is known now had the grid's depth pass and no sample of it. True: the
  //! waves stay; false: the frame makes them.
  bool Keep(int nFrame, bool bUnseen)
  {
    nUnseen = bUnseen ? nUnseen + 1 : 0;
    if (nMade >= 0 && nUnseen >= UNSEEN_FRAMES && nFrame - nMade < MAKE_EVERY)
      return true;
    nMade = nFrame;
    return false;
  }
};

#endif
