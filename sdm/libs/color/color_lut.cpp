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

#include "color_lut.h"

#include <algorithm>
#include <cmath>

namespace sdm {

namespace {

constexpr int kLutGridSize = 17;
constexpr int kLutGridEntries = kLutGridSize * kLutGridSize * kLutGridSize;
constexpr uint32_t kLutMax = 4095;
constexpr float kPanelGamma = 2.2f;

// PCC coefficients are fixed point with 15 fractional bits.
constexpr double kPccOne = 32768.0;
constexpr uint32_t kPccCoeffMask = 0x3ffff;
constexpr uint32_t kPccOffsetMask = 0xffff;
constexpr double kPccOffsetMax = 32760.0;

struct Chromaticity {
  double x;
  double y;
};

struct Primaries {
  Chromaticity red;
  Chromaticity green;
  Chromaticity blue;
};

constexpr Chromaticity kD65 = {0.3127, 0.3290};
constexpr Primaries kSrgbPrimaries = {{0.640, 0.330}, {0.300, 0.600}, {0.150, 0.060}};
constexpr Primaries kDisplayP3Primaries = {{0.680, 0.320}, {0.265, 0.690}, {0.150, 0.060}};
// The panels of tucana cover DCI-P3 and leave the factory with a D65 white.
constexpr Primaries kPanelPrimaries = kDisplayP3Primaries;

using Matrix = std::array<std::array<double, 3>, 3>;

Matrix Invert(const Matrix &m) {
  Matrix out;
  const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) -
                     m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                     m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
  for (int i = 0; i < 3; i++) {
    for (int j = 0; j < 3; j++) {
      const int a = (j + 1) % 3, b = (j + 2) % 3, c = (i + 1) % 3, d = (i + 2) % 3;
      out[i][j] = (m[a][c] * m[b][d] - m[a][d] * m[b][c]) / det;
    }
  }
  return out;
}

Matrix RgbToXyz(const Primaries &primaries) {
  const Chromaticity points[3] = {primaries.red, primaries.green, primaries.blue};
  Matrix m;
  for (int i = 0; i < 3; i++) {
    m[0][i] = points[i].x / points[i].y;
    m[1][i] = 1.0;
    m[2][i] = (1.0 - points[i].x - points[i].y) / points[i].y;
  }
  const double white[3] = {kD65.x / kD65.y, 1.0, (1.0 - kD65.x - kD65.y) / kD65.y};
  const Matrix inverse = Invert(m);
  for (int i = 0; i < 3; i++) {
    const double scale =
        inverse[i][0] * white[0] + inverse[i][1] * white[1] + inverse[i][2] * white[2];
    for (int row = 0; row < 3; row++) {
      m[row][i] *= scale;
    }
  }
  return m;
}

float SmoothStep(float low, float high, float value) {
  const float t = std::clamp((value - low) / (high - low), 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

ColorVector ApplyLinear(const ColorProfile &profile, const ColorMatrix &matrix,
                        const ColorVector &linear) {
  ColorVector out;
  for (int i = 0; i < 3; i++) {
    out[i] = matrix[i][0] * linear[0] + matrix[i][1] * linear[1] + matrix[i][2] * linear[2];
  }
  if (profile.enhanced) {
    // Grays and skin tones stay accurate, only vivid colors use the whole gamut of the panel.
    const float max = std::max({linear[0], linear[1], linear[2]});
    const float min = std::min({linear[0], linear[1], linear[2]});
    const float weight = max > 0.0f ? SmoothStep(0.35f, 1.0f, (max - min) / max) : 0.0f;
    for (int i = 0; i < 3; i++) {
      out[i] += (linear[i] - out[i]) * weight;
    }
  }
  for (int i = 0; i < 3; i++) {
    out[i] = std::clamp(out[i] * profile.white[i], 0.0f, 1.0f);
  }
  return out;
}

uint32_t ToPccCoeff(double value) {
  return static_cast<uint32_t>(std::lround(std::clamp(value, -3.99, 3.99) * kPccOne)) &
         kPccCoeffMask;
}

uint32_t ToPccOffset(double value) {
  return static_cast<uint32_t>(std::lround(std::clamp(value, -1.0, 1.0) * kPccOffsetMax)) &
         kPccOffsetMask;
}

}  // namespace

bool ColorProfile::IsIdentity() const {
  // Display P3 is the gamut of the panel.
  return gamut != ColorGamut::kSrgb && white == ColorVector{1.0f, 1.0f, 1.0f};
}

ColorMatrix GetPanelMatrix(ColorGamut gamut) {
  ColorMatrix out = {{{1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}}};
  if (gamut == ColorGamut::kNative) {
    return out;
  }
  const Matrix source =
      RgbToXyz(gamut == ColorGamut::kSrgb ? kSrgbPrimaries : kDisplayP3Primaries);
  const Matrix panel = Invert(RgbToXyz(kPanelPrimaries));
  for (int i = 0; i < 3; i++) {
    for (int j = 0; j < 3; j++) {
      out[i][j] = static_cast<float>(panel[i][0] * source[0][j] + panel[i][1] * source[1][j] +
                                     panel[i][2] * source[2][j]);
    }
  }
  return out;
}

ColorVector ApplyProfile(const ColorProfile &profile, const ColorVector &color) {
  ColorVector linear;
  for (int i = 0; i < 3; i++) {
    linear[i] = std::pow(std::clamp(color[i], 0.0f, 1.0f), kPanelGamma);
  }
  ColorVector out = ApplyLinear(profile, GetPanelMatrix(profile.gamut), linear);
  for (int i = 0; i < 3; i++) {
    out[i] = std::pow(out[i], 1.0f / kPanelGamma);
  }
  return out;
}

void FillGamutTable(const ColorProfile &profile, SDEGamutCfg *config) {
  const ColorMatrix matrix = GetPanelMatrix(profile.gamut);
  std::array<float, kLutGridSize> linear;
  for (int i = 0; i < kLutGridSize; i++) {
    linear[i] = std::pow(static_cast<float>(i) / (kLutGridSize - 1), kPanelGamma);
  }

  // Red changes fastest, then green, then blue. Consecutive entries go to the four tables in turn,
  // so that the hardware can read the corners of a cell at once.
  for (int i = 0; i < SDEGamutCfg::kGamutTableSize * SDEGamutCfg::kGamutTableNum; i++) {
    const int entry = std::min(i, kLutGridEntries - 1);
    const ColorVector out =
        ApplyLinear(profile, matrix,
                    {linear[entry % kLutGridSize], linear[(entry / kLutGridSize) % kLutGridSize],
                     linear[entry / (kLutGridSize * kLutGridSize)]});
    uint32_t code[3];
    for (int c = 0; c < 3; c++) {
      code[c] = static_cast<uint32_t>(
          std::lround(std::pow(out[c], 1.0f / kPanelGamma) * static_cast<float>(kLutMax)));
    }
    const int table = i % SDEGamutCfg::kGamutTableNum;
    const int index = i / SDEGamutCfg::kGamutTableNum;
    config->c0_data[table][index] = code[0];
    config->c1_c2_data[table][index] = (code[1] << 16) | code[2];
  }
}

void FillPcc(const double *transform, bool linear_light, const ColorVector &gain,
             SDEPccV4Cfg *config) {
  SDEPccV4Coeff *rows[3] = {&config->red, &config->green, &config->blue};
  for (int i = 0; i < 3; i++) {
    // The sum of a row is what the channel gives for white: the tint. The rest of the matrix, such as
    // saturation, keeps grays as they are and does not need a conversion.
    const double tint = transform[i] + transform[4 + i] + transform[8 + i];
    double scale = 1.0;
    if (linear_light && transform[12 + i] == 0.0 && tint > 0.0) {
      scale = std::pow(tint, 1.0 / kPanelGamma) / tint;
    }
    const double encoded_gain = std::pow(static_cast<double>(gain[i]), 1.0 / kPanelGamma);
    scale *= encoded_gain;
    *rows[i] = {};
    rows[i]->r = ToPccCoeff(transform[i] * scale);
    rows[i]->g = ToPccCoeff(transform[4 + i] * scale);
    rows[i]->b = ToPccCoeff(transform[8 + i] * scale);
    rows[i]->c = ToPccOffset(transform[12 + i] * encoded_gain);
  }
}

}  // namespace sdm
