#pragma once
#include "runtime/sky_defaults.h"
#include <array>
#include <iterator>
#include <string>
#include <string_view>

namespace remix::config {
  // Sky quality presets: the NUMOS settings that set the sky's GPU cost. High
  // is the defaults. A profile whose values match no row shows Custom.
  using SkyQualityValue = SkyDefault;
  struct SkyQuality {
    const char *name;
    std::array<SkyQualityValue, 5> values;
    // With the v3 haze the row keeps that haze's own grid (hazeDefaults).
    bool hazeGrid = false;
  };
  inline constexpr SkyQuality skyQualities[] = {
      {"Low",
       {{{"rtx.atmosphere.cloudMarchRate", "2"},
         {"rtx.atmosphere.cloudPerformancePreset", "1"},
         {"rtx.atmosphere.cloudViewSamplesMax", "64"},
         {"rtx.atmosphere.aerialPerspectiveFroxelSizePixels", "16"},
         {"rtx.atmosphere.aerialPerspectiveFroxelDepthSlices", "48"}}}},
      {"Medium",
       {{{"rtx.atmosphere.cloudMarchRate", "2"},
         {"rtx.atmosphere.cloudPerformancePreset", "1"},
         {"rtx.atmosphere.cloudViewSamplesMax", "96"},
         {"rtx.atmosphere.aerialPerspectiveFroxelSizePixels", "12"},
         {"rtx.atmosphere.aerialPerspectiveFroxelDepthSlices", "64"}}}},
      {"High",
       {{{"rtx.atmosphere.cloudMarchRate", "0"},
         {"rtx.atmosphere.cloudPerformancePreset", "0"},
         {"rtx.atmosphere.cloudViewSamplesMax", "128"},
         {"rtx.atmosphere.aerialPerspectiveFroxelSizePixels", "8"},
         {"rtx.atmosphere.aerialPerspectiveFroxelDepthSlices", "96"}}},
       true},
      {"Ultra",
       {{{"rtx.atmosphere.cloudMarchRate", "1"},
         {"rtx.atmosphere.cloudPerformancePreset", "0"},
         {"rtx.atmosphere.cloudViewSamplesMax", "192"},
         {"rtx.atmosphere.aerialPerspectiveFroxelSizePixels", "6"},
         {"rtx.atmosphere.aerialPerspectiveFroxelDepthSlices", "128"}}},
       true},
  };

  // The row's value for a setting with this haze.
  constexpr std::string_view skyQualityValue(const SkyQuality &row, const SkyQualityValue &setting, int hazeMode) {
    if (row.hazeGrid && hazeMode == 1)
      for (const auto &entry : hazeDefaults)
        if (entry.key == setting.key)
          return entry.value;
    return setting.value;
  }

#if REMIX_HAS_NUMOS
  // The row these values are; the number of rows when they are none.
  inline int skyQualityOf(const numos::Settings &values) {
    int row = 0;
    for (const auto &quality : skyQualities) {
      bool same = true;
      for (const auto &setting : quality.values)
        same &= numos::formatSetting(values, *numos::findSetting(setting.key)) ==
                skyQualityValue(quality, setting, values.hazeMode);
      if (same)
        break;
      ++row;
    }
    return row;
  }

  inline void applySkyQuality(AtmosphereValues &set, int row) {
    const int hazeMode = skyValues(set).hazeMode;
    for (const auto &setting : skyQualities[row].values)
      assignSkyValue(set, setting.key, skyQualityValue(skyQualities[row], setting, hazeMode));
  }

  // Another haze, at the quality chosen before.
  inline void setHazeMode(AtmosphereValues &set, int hazeMode) {
    const int quality = skyQualityOf(skyValues(set));
    set["rtx.atmosphere.hazeMode"] = std::to_string(hazeMode);
    if (quality < int(std::size(skyQualities)))
      applySkyQuality(set, quality);
  }
#endif
} // namespace remix::config
