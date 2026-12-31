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

#include <cutils/properties.h>
#include <log/log.h>
#include <private/color_interface.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "color_lut.h"

namespace sdm {

// The types of the post-processing blocks are declared by SDM and filled in here.
SDEPccV4Cfg *SDEPccV4Cfg::Init(uint32_t arg) { return new SDEPccV4Cfg(); }

SDEGamutCfgWrapper *SDEGamutCfgWrapper::Init(uint32_t arg) {
  if (arg != GAMUT_FINE_MODE) {
    return nullptr;
  }
  constexpr int kEntries = kGamutTableNum * kGamutTableSize;
  SDEGamutCfgWrapper *config = new SDEGamutCfgWrapper();
  config->buffer_ = new uint32_t[2 * kEntries]();
  config->mode = arg;
  config->map_en = 0;
  for (int i = 0; i < kGamutTableNum; i++) {
    config->tbl_size[i] = kGamutTableSize;
    config->c0_data[i] = config->buffer_ + i * kGamutTableSize;
    config->c1_c2_data[i] = config->buffer_ + kEntries + i * kGamutTableSize;
  }
  for (int i = 0; i < kGamutScaleoffTableNum; i++) {
    config->tbl_scale_off_sz[i] = 0;
    config->scale_off_data[i] = nullptr;
  }
  return config;
}

namespace {

constexpr const char *kWhiteBalanceProperty = "persist.vendor.openui.display.white_balance";
constexpr const char *kFodGainProperty = "persist.vendor.openui.display.fod_gain";
// The white of the panel gets redder in the high brightness that lights the fingerprint sensor.
constexpr ColorVector kFodGain = {0.92f, 1.03f, 1.05f};
constexpr ColorVector kNoGain = {1.0f, 1.0f, 1.0f};
constexpr int kColorTransformSize = 16;
using ColorTransform = std::array<double, kColorTransformSize>;
constexpr ColorTransform kIdentity = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

struct ColorMode {
  const char *name;
  ColorGamut gamut;
  bool enhanced;
};

// The position is the id of the mode.
constexpr ColorMode kModes[] = {
    {"native", ColorGamut::kNative, false},
    {"srgb", ColorGamut::kSrgb, false},
    {"display_p3", ColorGamut::kDisplayP3, false},
    {"srgb_enhanced", ColorGamut::kSrgb, true},
    {"display_p3_enhanced", ColorGamut::kDisplayP3, true},
};
constexpr int kModeCount = sizeof(kModes) / sizeof(kModes[0]);

// Gain of red, green and blue in thousandths, as "1000,985,960".
ColorVector ReadGain(const char *property, const ColorVector &fallback, int max) {
  char value[PROPERTY_VALUE_MAX] = {};
  int gain[3] = {};
  if (property_get(property, value, "") <= 0 ||
      sscanf(value, "%d,%d,%d", &gain[0], &gain[1], &gain[2]) != 3) {
    return fallback;
  }
  ColorVector out;
  for (int i = 0; i < 3; i++) {
    out[i] = static_cast<float>(std::clamp(gain[i], 700, max)) / 1000.0f;
  }
  return out;
}

class ColorManagerImpl : public ColorInterface {
 public:
  explicit ColorManagerImpl(const PPHWAttributes &attributes)
      : has_gamut_(attributes.version.version[kGlobalColorFeatureGamut] ==
                   PPFeatureVersion::kSDEGamutV4),
        has_pcc_(attributes.version.version[kGlobalColorFeaturePcc] ==
                 PPFeatureVersion::kSDEPccV4) {
    ALOGI("Color of %s: 3D LUT %d, PCC %d", attributes.panel_name, has_gamut_, has_pcc_);
  }
  virtual ~ColorManagerImpl() {}

  bool IsSupported() const { return has_gamut_ && has_pcc_; }

  DisplayError ColorSVCRequestRoute(const PPDisplayAPIPayload &in_payload,
                                    PPDisplayAPIPayload *out_payload,
                                    PPFeaturesConfig *out_features,
                                    PPPendingParams *pending_action) override {
    return kErrorNotSupported;
  }

  DisplayError ColorIntfSetColorTransform(PPFeaturesConfig *out_features, uint32_t disp_id,
                                          uint32_t length, const double *trans_data) override {
    if (!out_features || !trans_data || length != kColorTransformSize) {
      return kErrorParameters;
    }
    // The block only has linear terms and an offset.
    if (trans_data[3] != 0.0 || trans_data[7] != 0.0 || trans_data[11] != 0.0 ||
        trans_data[15] != 1.0) {
      return kErrorNotSupported;
    }

    std::copy_n(trans_data, kColorTransformSize, transform_.begin());
    return InstallPcc(out_features);
  }

  DisplayError ColorIntfSetFodIllumination(PPFeaturesConfig *out_features, bool enable) override {
    if (!out_features) {
      return kErrorParameters;
    }
    if (enable == fod_illumination_) {
      return kErrorNone;
    }
    fod_illumination_ = enable;
    fod_gain_ = enable ? ReadGain(kFodGainProperty, kFodGain, 1300) : kNoGain;
    return InstallPcc(out_features);
  }

  DisplayError ColorIntfSetDisplayMode(PPFeaturesConfig *out_features, uint32_t disp_id,
                                       int32_t mode_id) override {
    if (!out_features || mode_id < 0 || mode_id >= kModeCount) {
      return kErrorParameters;
    }
    ColorProfile profile;
    profile.gamut = kModes[mode_id].gamut;
    profile.enhanced = kModes[mode_id].enhanced;
    profile.white = ReadGain(kWhiteBalanceProperty, kNoGain, 1000);

    auto *feature =
        TPPFeatureInfo<SDEGamutCfgWrapper>::Init(SDEGamutCfgWrapper::GAMUT_FINE_MODE);
    if (!feature) {
      return kErrorMemory;
    }
    feature->feature_version_ = PPFeatureVersion::kSDEGamutV4;
    feature->feature_id_ = kGlobalColorFeatureGamut;
    if (profile.IsIdentity()) {
      feature->enable_flags_ = kOpsDisable;
    } else {
      feature->enable_flags_ = kOpsEnable;
      FillGamutTable(profile, feature->GetParamsReference()->GetConfig());
    }
    mode_id_ = mode_id;
    ALOGI("Color mode %s", kModes[mode_id].name);
    return Install(out_features, feature);
  }

  DisplayError ColorIntfGetNumDisplayModes(PPFeaturesConfig *out_features, uint32_t disp_id,
                                           uint32_t *mode_cnt) override {
    if (!mode_cnt) {
      return kErrorParameters;
    }
    *mode_cnt = kModeCount;
    return kErrorNone;
  }

  DisplayError ColorIntfEnumerateDisplayModes(PPFeaturesConfig *out_features, uint32_t disp_id,
                                              SDEDisplayMode *modes, uint32_t *mode_cnt) override {
    if (!modes || !mode_cnt || *mode_cnt < static_cast<uint32_t>(kModeCount)) {
      return kErrorParameters;
    }
    for (int i = 0; i < kModeCount; i++) {
      modes[i].id = i;
      strlcpy(modes[i].name, kModes[i].name, sizeof(modes[i].name));
    }
    *mode_cnt = kModeCount;
    return kErrorNone;
  }

  DisplayError ColorIntfGetModeInfo(PPFeaturesConfig *out_features, uint32_t disp_id,
                                    int32_t mode_id, AttrVal *query) override {
    if (!query || mode_id < 0 || mode_id >= kModeCount) {
      return kErrorParameters;
    }
    const ColorMode &mode = kModes[mode_id];
    const std::string &gamut = mode.gamut == ColorGamut::kSrgb        ? kSrgb
                               : mode.gamut == ColorGamut::kDisplayP3 ? kDcip3
                                                                      : kNative;
    query->clear();
    query->emplace_back(kColorGamutAttribute, gamut);
    query->emplace_back(kDynamicRangeAttribute, kSdr);
    query->emplace_back(kPictureQualityAttribute, mode.enhanced ? kEnhanced : kStandard);
    return kErrorNone;
  }

  DisplayError ColorIntfGetDefaultModeID(PPFeaturesConfig *out_features, uint32_t disp_id,
                                         int32_t *mode_id) override {
    if (!mode_id) {
      return kErrorParameters;
    }
    *mode_id = 0;
    return kErrorNone;
  }

  DisplayError ColorIntfCombineColorModes() override { return kErrorNone; }

 private:
  DisplayError InstallPcc(PPFeaturesConfig *out_features) {
    const bool identity = transform_ == kIdentity && fod_gain_ == kNoGain;

    auto *feature = TPPFeatureInfo<SDEPccV4Cfg>::Init();
    if (!feature) {
      return kErrorMemory;
    }
    feature->feature_version_ = PPFeatureVersion::kSDEPccV4;
    feature->feature_id_ = kGlobalColorFeaturePcc;
    feature->enable_flags_ = identity ? kOpsDisable : kOpsEnable;
    // The framework sends the matrices for linear light except with the native mode. The transform
    // is sent again after each change of mode.
    FillPcc(transform_.data(), kModes[mode_id_].gamut != ColorGamut::kNative, fod_gain_,
            feature->GetParamsReference()->GetConfig());
    return Install(out_features, feature);
  }

  DisplayError Install(PPFeaturesConfig *out_features, PPFeatureInfo *feature) {
    Locker &locker(out_features->GetLocker());
    SCOPE_LOCK(locker);
    out_features->AddFeature(feature->feature_id_, feature);
    out_features->MarkAsDirty();
    return kErrorNone;
  }

  const bool has_gamut_;
  const bool has_pcc_;
  int32_t mode_id_ = 0;
  ColorTransform transform_ = kIdentity;
  bool fod_illumination_ = false;
  ColorVector fod_gain_ = kNoGain;
};

std::mutex g_lock;
std::map<int32_t, std::unique_ptr<ColorManagerImpl>> g_managers;

}  // namespace

}  // namespace sdm

// The interface header has types with these names inside the namespace.
extern "C" sdm::DisplayError CreateColorInterface(uint16_t version, int32_t display_id,
                                                  sdm::DisplayType type,
                                                  const sdm::PPHWAttributes &attributes,
                                                  sdm::ColorInterface **interface) {
  if (!interface || (version >> 8) != COLOR_REVISION_MAJOR) {
    return sdm::kErrorParameters;
  }
  // Only the panel has the post-processing blocks.
  if (type != sdm::kBuiltIn) {
    return sdm::kErrorNotSupported;
  }
  auto manager = std::make_unique<sdm::ColorManagerImpl>(attributes);
  if (!manager->IsSupported()) {
    return sdm::kErrorNotSupported;
  }
  std::lock_guard<std::mutex> lock(sdm::g_lock);
  *interface = manager.get();
  sdm::g_managers[display_id] = std::move(manager);
  return sdm::kErrorNone;
}

extern "C" sdm::DisplayError DestroyColorInterface(int32_t display_id) {
  std::lock_guard<std::mutex> lock(sdm::g_lock);
  sdm::g_managers.erase(display_id);
  return sdm::kErrorNone;
}
