// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: DisplayGammaTests.cpp
//	Description: The curve of the menu's Gamma, Brightness and Contrast
//	(DisplayGamma.h) against the ramps the original renderer gives the
//	display (GetDeviceGammaRamp while it ran).
//
//////////////////////////////////////////////////////////////////////

#include "TestFramework.h"
#include "DisplayGamma.h"

XR_TEST(DisplayGamma_AsTheOriginal)
{
  static const int Points[6] = { 0, 16, 64, 128, 192, 255 };
  static const struct
  {
    float fGamma, fBrightness, fContrast;
    int Ramp[6];
  } Measured[] = {
    { 1.5f, 0.5f, 0.5f, { 0, 10348, 26075, 41392, 54239, 65535 } },
    { 0.7f, 0.5f, 0.5f, { 0, 1255, 9095, 24482, 43693, 65535 } },
    { 1, 0.6f, 0.5f, { 3276, 7388, 19724, 36172, 52620, 65535 } },
    { 1, 1, 0.5f, { 16384, 20496, 32832, 49280, 65535, 65535 } },
    { 1, 0, 0.5f, { 0, 0, 64, 16512, 32960, 49151 } },
    { 1, 0.5f, 0.7f, { 0, 0, 13184, 32921, 52659, 65535 } },
    { 1, 0.5f, 1, { 0, 0, 8288, 32960, 57632, 65535 } },
    { 1, 0.5f, 0, { 16384, 18440, 24608, 32832, 41056, 49151 } },
    { 1, 0.3f, 0.7f, { 0, 0, 6630, 26368, 46105, 65534 } },
    { 1.753f, 0.4f, 0.4f, { 0, 12156, 26806, 39807, 50166, 58981 } },
    { 1.753f, 0.5f, 0.7f, { 0, 9654, 29188, 46522, 60335, 65535 } },
  };
  for (const auto &m : Measured)
  {
    const SDisplayGamma g = SDisplayGamma::Make(m.fGamma, m.fBrightness, m.fContrast);
    CHECK(!g.IsNeutral());
    for (int i = 0; i < 6; i++)
      CHECK_NEAR(g.Apply(Points[i] / 255.0f) * 65535, (float)m.Ramp[i], 3.0f);
  }
}

XR_TEST(DisplayGamma_Neutral)
{
  CHECK(SDisplayGamma::Make(1, 0.5f, 0.5f).IsNeutral());
  CHECK(!SDisplayGamma::Make(1.05f, 0.5f, 0.5f).IsNeutral());
  CHECK(!SDisplayGamma::Make(1, 0.48f, 0.5f).IsNeutral());
  CHECK(!SDisplayGamma::Make(1, 0.5f, 0.52f).IsNeutral());
}
