#pragma once
#include <numos/settings.h>
#include <numos/shaders.h>
#include <cstdint>

// Which NUMOS passes a frame can dispatch, so that only those are compiled.
// Plain functions of the settings, tested without a device (tests/sky/passes.cpp).
namespace remix::sky {
  // Work NUMOS does only while a setting asks for it. The sky leaves such a
  // setting off until the feature's passes are compiled. In the order the
  // sky goes through them: a later feature's passes depend on the earlier ones.
  enum class Feature : uint32_t {
    FogLightTable,
    FogLightTableCheck,
    RollNoise,
    SkyVisibilityCells,
    SkyCellFilter,
    SunShadowMap,
    FarSunInterval,
    LitMediumInterval,
    FarLutInterval,
    SkyFogLut,
    SkyFogLutCheck,
    CloudFogShortcut,
    CloudHalfMarch,
    CloudUnseenTiles,
    Altocumulus,
    Count
  };

  // NUMOS's fast cloud march: the performance preset, or its low quality level.
  inline bool fastCloudMarch(const numos::Settings &s) { return s.cloudPerformancePreset == 1 || s.qualityLevel >= 2; }

  // Whether the settings ask for the feature. NUMOS may still leave it out of a frame.
  inline bool featureOn(Feature feature, const numos::Settings &s) {
    const bool v3 = s.hazeMode != 0;
    switch (feature) {
    case Feature::FogLightTable:
      return v3 && s.hazeFogLightTable;
    case Feature::FogLightTableCheck:
      return v3 && s.hazeFogLightTable && s.hazeFogLightTableCheck;
    case Feature::RollNoise:
      return v3 && s.hazeRollNoiseTexture;
    case Feature::SkyVisibilityCells:
      return v3 && (s.hazeSkyVisibilityCellPixels > 0 || s.hazeSkyVisibilitySlices > 0);
    case Feature::SkyCellFilter:
      return featureOn(Feature::SkyVisibilityCells, s) && s.hazeSkyVisibilityCellFilter;
    case Feature::SunShadowMap:
      return v3 && s.hazeSunShadowMap > 0;
    case Feature::FarSunInterval:
      return v3 && s.hazeFarSunInterval > 1;
    case Feature::LitMediumInterval:
      return v3 && s.hazeLitMediumInterval > 1;
    case Feature::FarLutInterval:
      return s.aerialPerspectiveFarLutInterval > 1;
    case Feature::SkyFogLut:
      return v3 && s.hazeSkyFogLut;
    case Feature::SkyFogLutCheck:
      return v3 && s.hazeSkyFogLut && s.hazeSkyFogLutCheck;
    case Feature::CloudFogShortcut:
      return v3 && s.hazeCloudFogShortcut;
    case Feature::CloudHalfMarch:
      return s.cloudMarchRate == 4 || (s.cloudMarchRate == 0 && s.cloudMarchHalfAuto);
    case Feature::CloudUnseenTiles:
      return s.cloudSkipUnseenTiles;
    case Feature::Altocumulus:
      return s.cloudAltocumulusEnable;
    case Feature::Count:
      break;
    }
    return false;
  }

  // The settings without the feature: the full work in its place, or no altocumulus.
  inline void switchOff(Feature feature, numos::Settings &s) {
    switch (feature) {
    case Feature::FogLightTable:
      s.hazeFogLightTable = false;
      break;
    case Feature::FogLightTableCheck:
      s.hazeFogLightTableCheck = false;
      break;
    case Feature::RollNoise:
      s.hazeRollNoiseTexture = false;
      break;
    case Feature::SkyVisibilityCells:
      s.hazeSkyVisibilityCellPixels = s.hazeSkyVisibilitySlices = 0;
      break;
    case Feature::SkyCellFilter:
      s.hazeSkyVisibilityCellFilter = false;
      break;
    case Feature::SunShadowMap:
      s.hazeSunShadowMap = 0;
      break;
    case Feature::FarSunInterval:
      s.hazeFarSunInterval = 1;
      break;
    case Feature::LitMediumInterval:
      s.hazeLitMediumInterval = 1;
      break;
    case Feature::FarLutInterval:
      s.aerialPerspectiveFarLutInterval = 1;
      break;
    case Feature::SkyFogLut:
      s.hazeSkyFogLut = false;
      break;
    case Feature::SkyFogLutCheck:
      s.hazeSkyFogLutCheck = false;
      break;
    case Feature::CloudFogShortcut:
      s.hazeCloudFogShortcut = false;
      break;
    case Feature::CloudHalfMarch:
      s.cloudMarchRate = 0;
      s.cloudMarchHalfAuto = false;
      break;
    case Feature::CloudUnseenTiles:
      s.cloudSkipUnseenTiles = false;
      break;
    case Feature::Altocumulus:
      s.cloudAltocumulusEnable = false;
      break;
    case Feature::Count:
      break;
    }
  }

  // visit(pass) for each pass the feature adds with these settings; none while
  // it is off. The lit medium has a variant for each combination of the fog
  // light table, the noise volume and the interval; NUMOS goes without the
  // table in some weather, so the variants without it are visited too.
  template <typename Visit> void visitFeaturePasses(Feature feature, const numos::Settings &s, Visit &&visit) {
    using enum numos::PassId;
    if (!featureOn(feature, s))
      return;
    const bool table = featureOn(Feature::FogLightTable, s), roll = featureOn(Feature::RollNoise, s);
    const bool fast = fastCloudMarch(s);
    switch (feature) {
    case Feature::FogLightTable:
      visit(haze_v3_fog_light_table);
      visit(haze_v3_lit_medium_table);
      break;
    case Feature::FogLightTableCheck:
      visit(haze_v3_fog_light_table_check);
      break;
    case Feature::RollNoise:
      visit(haze_v3_roll_noise_bake);
      visit(haze_v3_lit_medium_roll);
      if (table)
        visit(haze_v3_lit_medium_table_roll);
      break;
    case Feature::SkyVisibilityCells:
      visit(haze_v3_sky_visibility);
      visit(aerial_perspective_froxel_filter_sky_upsample);
      break;
    case Feature::SkyCellFilter:
      visit(haze_v3_sky_cell_filter);
      break;
    case Feature::SunShadowMap:
      visit(haze_v3_sun_map);
      visit(aerial_perspective_froxel_lighting_traced_sunmap);
      break;
    case Feature::FarSunInterval:
      visit(haze_v3_far_sun_interval);
      break;
    case Feature::LitMediumInterval:
      visit(roll ? haze_v3_lit_medium_roll_interval : haze_v3_lit_medium_interval);
      if (table)
        visit(roll ? haze_v3_lit_medium_table_roll_interval : haze_v3_lit_medium_table_interval);
      break;
    case Feature::FarLutInterval:
      visit(aerial_perspective_far_interval);
      break;
    case Feature::SkyFogLut:
      visit(haze_v3_sky_fog_lut);
      break;
    case Feature::SkyFogLutCheck:
      visit(haze_v3_sky_fog_check);
      break;
    case Feature::CloudHalfMarch:
      visit(fast ? cloud_render_march_half_fast : cloud_render_march_half);
      visit(cloud_render_rebuild_half);
      visit(fast ? cloud_render_fallback_half_fast : cloud_render_fallback_half);
      break;
    case Feature::CloudUnseenTiles:
      visit(cloud_render_tiles);
      break;
    case Feature::Altocumulus:
      visit(cloud_altocumulus_map);
      visit(cloud_altocumulus_map_mip);
      break;
    case Feature::CloudFogShortcut: // the composite's alone
    case Feature::Count:
      break;
    }
  }

  // Whether a frame with these settings can dispatch the pass. What NUMOS
  // decides per frame (the cloud march rate's Auto, clouds in view) counts as possible.
  inline bool passNeeded(numos::PassId pass, const numos::Settings &s) {
    using enum numos::PassId;
    const bool reference = s.cloudProfilingMode == 9, fast = fastCloudMarch(s);
    const bool fullSamples = s.cloudQuarterMarchSchedule >= 2;
    const bool v3 = s.hazeMode != 0;
    switch (pass) {
    // The screen clouds: the reference tracer alone, or the march at any rate,
    // with the sun shadows of the performance preset or without.
    case cloud_render_reference:
      return reference;
    case cloud_render:
    case cloud_render_march:
    case cloud_render_fallback:
      return !reference && !fast;
    case cloud_render_fast:
    case cloud_render_march_fast:
    case cloud_render_fallback_fast:
      return !reference && fast;
    // Full-precision samples: the split quarter march's schedules 2 and 3.
    case cloud_render_march_full:
      return !reference && !fast && fullSamples;
    case cloud_render_march_full_fast:
      return !reference && fast && fullSamples;
    case cloud_render_rebuild_full:
      return !reference && fullSamples;
    case cloud_render_rebuild:
      return !reference;
    // The haze's own passes. Both kinds share the far field, the light cull
    // and the froxels' visibility.
    case aerial_perspective_froxel_lighting:
    case aerial_perspective_froxel_integrate:
      return !v3;
    case haze_v3_far_sun:
    case haze_v3_volume_mask:
    case haze_v3_lit_medium:
    case haze_v3_integrate:
      return v3;
    case haze_v3_reference:
    case haze_v3_reference_traced:
      return s.hazeMode == 2;
    case haze_v3_fog_light_table:
    case haze_v3_fog_light_table_check:
    case haze_v3_roll_noise_bake:
    case haze_v3_lit_medium_table:
    case haze_v3_lit_medium_roll:
    case haze_v3_lit_medium_table_roll:
    case haze_v3_lit_medium_interval:
    case haze_v3_lit_medium_roll_interval:
    case haze_v3_lit_medium_table_interval:
    case haze_v3_lit_medium_table_roll_interval:
    case haze_v3_sky_visibility:
    case haze_v3_sky_cell_filter:
    case haze_v3_sun_map:
    case haze_v3_far_sun_interval:
    case haze_v3_sky_fog_lut:
    case haze_v3_sky_fog_check:
    case aerial_perspective_far_interval:
    case aerial_perspective_froxel_filter_sky_upsample:
    case aerial_perspective_froxel_lighting_traced_sunmap:
    case cloud_render_march_half:
    case cloud_render_march_half_fast:
    case cloud_render_rebuild_half:
    case cloud_render_fallback_half:
    case cloud_render_fallback_half_fast:
    case cloud_render_tiles:
    case cloud_altocumulus_map:
    case cloud_altocumulus_map_mip: {
      bool needed = false;
      for (uint32_t i = 0; i < uint32_t(Feature::Count); ++i)
        visitFeaturePasses(Feature(i), s, [&](numos::PassId id) { needed |= id == pass; });
      return needed;
    }
    default:
      return true;
    }
  }

  // The build of the sky's own haze shaders the settings call for: 0 the
  // legacy haze, 1 v3, 2 v3 that reads the fog light table, the rolling fog's
  // noise volume and the sky fog table, 3 those and the cloud fog shortcut.
  inline uint32_t hazeVariant(const numos::Settings &s) {
    if (s.hazeMode == 0)
      return 0;
    if (featureOn(Feature::CloudFogShortcut, s))
      return 3;
    return featureOn(Feature::FogLightTable, s) || featureOn(Feature::RollNoise, s) || featureOn(Feature::SkyFogLut, s)
               ? 2
               : 1;
  }

  // Whether the pass traces the scene: it never runs without ray queries.
  inline bool tracesScene(uint32_t pass) {
    const auto &info = numos::passInfo(pass);
    for (uint32_t i = 0; i < info.bindingCount; ++i)
      if (info.bindings[i].kind == numos::BindingKind::AccelerationStructure)
        return true;
    return false;
  }

  // The settings to draw this frame while `ready(pass)` says some passes are
  // still compiling: the wanted ones without the features that wait and, where
  // the wanted haze itself waits, with the other haze if that one is compiled.
  // `hostReady(v3)` says the same of the sky's own passes for the v3 haze or
  // the legacy one. False when nothing can be drawn. ready() is true for
  // passes that never run.
  template <typename Ready, typename HostReady>
  bool drawableSettings(const numos::Settings &wanted, Ready &&ready, HostReady &&hostReady, numos::Settings &drawn) {
    const auto complete = [&](const numos::Settings &s) {
      for (uint32_t pass = 0; pass < numos::passCount(); ++pass)
        if (passNeeded(numos::PassId(pass), s) && !ready(pass))
          return false;
      return bool(hostReady(s.hazeMode != 0));
    };
    drawn = wanted;
    for (uint32_t i = 0; i < uint32_t(Feature::Count); ++i) {
      bool compiled = true;
      visitFeaturePasses(Feature(i), drawn, [&](numos::PassId id) { compiled &= bool(ready(uint32_t(id))); });
      if (!compiled)
        switchOff(Feature(i), drawn);
    }
    if (complete(drawn))
      return true;
    drawn.hazeMode = drawn.hazeMode == 0 ? 1 : 0;
    if (complete(drawn))
      return true;
    // Reference mode draws as v3 until its own passes are there.
    if (wanted.hazeMode == 2) {
      drawn.hazeMode = 1;
      return complete(drawn);
    }
    return false;
  }
} // namespace remix::sky
