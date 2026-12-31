/*
 * Copyright (C) 2026 OpenUI Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef __COLOR_LUT_H__
#define __COLOR_LUT_H__

#include <private/color_params.h>

#include <array>

namespace sdm {

using ColorVector = std::array<float, 3>;
using ColorMatrix = std::array<ColorVector, 3>;

enum class ColorGamut { kNative, kSrgb, kDisplayP3 };

struct ColorProfile {
  ColorGamut gamut = ColorGamut::kNative;
  // Stretch the colors to the gamut of the panel as they get more saturated.
  bool enhanced = false;
  // Linear gain of each channel, to correct the white of the panel. 1 at most.
  ColorVector white = {1.0f, 1.0f, 1.0f};

  bool IsIdentity() const;
};

// Matrix from the linear RGB of a gamut to the linear RGB of the panel.
ColorMatrix GetPanelMatrix(ColorGamut gamut);

// One color through the profile, with values from 0 to 1 in the gamma of the panel.
ColorVector ApplyProfile(const ColorProfile &profile, const ColorVector &color);

// Fill a 17x17x17 table in the layout of the display processor.
void FillGamutTable(const ColorProfile &profile, SDEGamutCfg *config);

// Column-major 4x4 matrix, as SurfaceFlinger sends it, to the coefficients of the PCC block. The block
// works on gamma-encoded values: with linear_light, tints meant for linear light are converted.
// gain is one more tint, always for linear light.
void FillPcc(const double *transform, bool linear_light, const ColorVector &gain,
             SDEPccV4Cfg *config);

}  // namespace sdm

#endif  // __COLOR_LUT_H__
