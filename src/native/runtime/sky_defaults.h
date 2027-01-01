#pragma once
#include <algorithm>
#include <map>
#include <span>
#include <string>
#include <string_view>
#if REMIX_HAS_NUMOS
#include <numos/settings.h>
#endif

namespace remix::config {
  struct SkyDefault {
    std::string_view key, value;
  };
  // What the v3 haze (rtx.atmosphere.hazeMode 1) has in place of NUMOS's own
  // defaults: the fast settings, tested together. The wide, capped grid shows
  // rings of squares around the sun without hazeSunPhasePerPixel. Neither the
  // older haze nor the reference (mode 2) takes any of them.
  inline constexpr SkyDefault hazeDefaults[] = {
      {"rtx.atmosphere.aerialPerspectiveFroxelSizePixels", "6"},
      {"rtx.atmosphere.aerialPerspectiveFroxelDepthSlices", "160"},
      {"rtx.atmosphere.aerialPerspectiveFroxelLinearDepthMeters", "8"},
      {"rtx.atmosphere.aerialPerspectiveFroxelMaxColumns", "320"},
      {"rtx.atmosphere.hazeSunPhasePerPixel", "True"},
      {"rtx.atmosphere.hazeSunShadowMap", "2"},
      {"rtx.atmosphere.hazeSkyVisibilityCellPixels", "12"},
      {"rtx.atmosphere.hazeSkyVisibilitySlices", "96"},
      {"rtx.atmosphere.hazeFarSunInterval", "2"},
      {"rtx.atmosphere.hazeRollSkipThinFog", "True"},
      {"rtx.atmosphere.hazeFogLightTable", "True"},
      {"rtx.atmosphere.hazeRollNoiseTexture", "True"},
  };

  // The Sky tab's boxes for the v3 haze's speed. The first two are on by the
  // defaults above; the third holds what was not tested with them.
  inline constexpr SkyDefault hazeTables[] = {
      {"rtx.atmosphere.hazeFogLightTable", "True"},
      {"rtx.atmosphere.hazeRollNoiseTexture", "True"},
      {"rtx.atmosphere.hazeRollSkipThinFog", "True"},
  };
  inline constexpr SkyDefault hazeCoarseShadows[] = {
      {"rtx.atmosphere.hazeSunShadowMap", "2"},
      {"rtx.atmosphere.hazeSkyVisibilityCellPixels", "12"},
      {"rtx.atmosphere.hazeSkyVisibilitySlices", "96"},
      {"rtx.atmosphere.hazeFarSunInterval", "2"},
  };
  inline constexpr SkyDefault hazeMoreShortcuts[] = {
      {"rtx.atmosphere.hazeSkyFogLut", "True"},         {"rtx.atmosphere.hazeCloudFogShortcut", "True"},
      {"rtx.atmosphere.hazeSkipEmptyInterior", "True"}, {"rtx.atmosphere.hazeSkyVisibilityCellFilter", "True"},
      {"rtx.atmosphere.hazeLitMediumInterval", "2"},    {"rtx.atmosphere.aerialPerspectiveFarLutInterval", "2"},
  };

#if REMIX_HAS_NUMOS
  // NUMOS settings set by the profile or the host, by key (SkySettings::atmosphere).
  using AtmosphereValues = std::map<std::string, std::string>;

  // The settings in force: the set values over the defaults of their haze.
  inline numos::Settings skyValues(const AtmosphereValues &set) {
    numos::Settings result;
    for (const auto &[key, value] : set)
      numos::setSetting(result, key, value);
    if (result.hazeMode == 1)
      for (const auto &entry : hazeDefaults)
        if (!set.contains(std::string(entry.key)))
          numos::setSetting(result, entry.key, entry.value);
    return result;
  }

  // For a frame whose haze is not v3 after all (its shaders still compile, or
  // the device cannot run it): takes the v3 defaults out again.
  inline void dropHazeDefaults(const AtmosphereValues &set, numos::Settings &values) {
    static const numos::Settings plain;
    for (const auto &entry : hazeDefaults)
      if (const auto *info = numos::findSetting(entry.key); info && !set.contains(info->key))
        numos::setSetting(values, entry.key, numos::formatSetting(plain, *info));
  }

  // Gives a setting this value: nothing stays set where that is its default.
  inline void assignSkyValue(AtmosphereValues &set, std::string_view key, std::string_view value) {
    set.erase(std::string(key));
    const auto *info = numos::findSetting(key);
    if (info && numos::formatSetting(skyValues(set), *info) != value)
      set[info->key] = std::string(value);
  }

  // A whole configuration (a seed) in place of what is set. Settings of the
  // machine, like the quality level, are not part of one and stay.
  inline void replaceSkyValues(AtmosphereValues &set, const numos::Settings &values) {
    std::erase_if(set, [](const auto &entry) {
      const auto *info = numos::findSetting(entry.first);
      return !info || !(info->flags & numos::NUMOS_SETTING_NO_SEED);
    });
    if (values.hazeMode)
      set["rtx.atmosphere.hazeMode"] = std::to_string(values.hazeMode);
    const auto defaults = skyValues(set);
    for (const auto &info : numos::settingInfos())
      if (!numos::isDeprecated(info) && !(info.flags & numos::NUMOS_SETTING_NO_SEED) &&
          numos::formatSetting(values, info) != numos::formatSetting(defaults, info))
        set[info.key] = numos::formatSetting(values, info);
  }

  // Settings that are switched together: on while all have their values, off
  // with NUMOS's own defaults.
  inline bool skyGroupOn(const numos::Settings &values, std::span<const SkyDefault> group) {
    return std::all_of(group.begin(), group.end(), [&](const SkyDefault &entry) {
      const auto *info = numos::findSetting(entry.key);
      return info && numos::formatSetting(values, *info) == entry.value;
    });
  }
  inline void switchSkyGroup(AtmosphereValues &set, std::span<const SkyDefault> group, bool on) {
    static const numos::Settings plain;
    for (const auto &entry : group)
      if (const auto *info = numos::findSetting(entry.key))
        assignSkyValue(set, entry.key, on ? std::string(entry.value) : numos::formatSetting(plain, *info));
  }
#endif
} // namespace remix::config
