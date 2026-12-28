// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: DisplayGamma.h
//	Description: The curve of the menu's Gamma, Brightness and Contrast
//	(r_Gamma, r_Brightness, r_Contrast): the original renderer gives it to
//	the display as its gamma ramp (measured with GetDeviceGammaRamp),
//	XRenderD3D12 draws the frame through it last (HdrOutput.cpp), so that
//	the desktop keeps its own.
//
//////////////////////////////////////////////////////////////////////

#ifndef XRENDERD3D12_DISPLAYGAMMA_H
#define XRENDERD3D12_DISPLAYGAMMA_H

#include <algorithm>
#include <cmath>

//! out = (in^fExponent - 0.5) * fSlope + fCentre, clamped to 0..1.
struct SDisplayGamma
{
  float fExponent = 1, fSlope = 1, fCentre = 0.5f;

  static SDisplayGamma Make(float fGamma, float fBrightness, float fContrast)
  {
    SDisplayGamma g;
    g.fExponent = 1 / std::clamp(fGamma, 0.1f, 10.0f);
    g.fSlope = 0.5f + std::clamp(fContrast, 0.0f, 1.0f);
    g.fCentre = 0.5f + 0.5f * (std::clamp(fBrightness, 0.0f, 1.0f) - 0.5f);
    return g;
  }

  float Apply(float x) const { return std::clamp((powf(std::clamp(x, 0.0f, 1.0f), fExponent) - 0.5f) * fSlope + fCentre, 0.0f, 1.0f); }

  //! Changes no 8-bit value: nothing to draw.
  bool IsNeutral() const { return fabsf(fExponent - 1) < 1e-3f && fabsf(fSlope - 1) < 1e-3f && fabsf(fCentre - 0.5f) < 1e-3f; }
};

#endif
