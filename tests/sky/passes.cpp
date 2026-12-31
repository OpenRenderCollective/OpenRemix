// Which NUMOS passes the sky compiles (sky/passes.h): every pass NUMOS can
// dispatch with some settings is asked for with them, a feature's passes only
// with the feature, and what still compiles is left out of the frame.
#include "sky/passes.h"
#include <cstdio>
#include <set>

using namespace remix::sky;
using numos::PassId;

namespace {
  int failures = 0;
  void expect(bool condition, const char *what) {
    if (!condition) {
      std::fprintf(stderr, "FAILED: %s\n", what);
      ++failures;
    }
  }

  std::set<uint32_t> passes(const numos::Settings &settings) {
    std::set<uint32_t> result;
    for (uint32_t pass = 0; pass < numos::passCount(); ++pass)
      if (passNeeded(PassId(pass), settings))
        result.insert(pass);
    return result;
  }

  void turnOn(Feature feature, numos::Settings &s) {
    switch (feature) {
    case Feature::FogLightTable:
      s.hazeFogLightTable = true;
      break;
    case Feature::FogLightTableCheck:
      s.hazeFogLightTable = s.hazeFogLightTableCheck = true;
      break;
    case Feature::RollNoise:
      s.hazeRollNoiseTexture = true;
      break;
    case Feature::SkyVisibilityCells:
      s.hazeSkyVisibilityCellPixels = 32;
      break;
    case Feature::SkyCellFilter:
      s.hazeSkyVisibilityCellPixels = 32;
      s.hazeSkyVisibilityCellFilter = true;
      break;
    case Feature::SunShadowMap:
      s.hazeSunShadowMap = 1;
      break;
    case Feature::FarSunInterval:
      s.hazeFarSunInterval = 2;
      break;
    case Feature::LitMediumInterval:
      s.hazeLitMediumInterval = 2;
      break;
    case Feature::FarLutInterval:
      s.aerialPerspectiveFarLutInterval = 2;
      break;
    case Feature::SkyFogLut:
      s.hazeSkyFogLut = true;
      break;
    case Feature::SkyFogLutCheck:
      s.hazeSkyFogLut = s.hazeSkyFogLutCheck = true;
      break;
    case Feature::CloudFogShortcut:
      s.hazeCloudFogShortcut = true;
      break;
    case Feature::CloudHalfMarch:
      s.cloudMarchRate = 4;
      break;
    case Feature::CloudUnseenTiles:
      s.cloudSkipUnseenTiles = true;
      break;
    case Feature::Altocumulus:
      s.cloudAltocumulusEnable = true;
      break;
    case Feature::Count:
      break;
    }
  }
} // namespace

int main() {
  numos::Settings legacy, v3;
  v3.hazeMode = 1;

  // NUMOS's defaults: no feature, and neither haze asks for the other's passes.
  for (uint32_t i = 0; i < uint32_t(Feature::Count); ++i)
    expect(!featureOn(Feature(i), legacy) && !featureOn(Feature(i), v3), "features are off by default");
  expect(!passes(legacy).contains(uint32_t(PassId::haze_v3_lit_medium)), "the legacy haze needs no v3 pass");
  expect(passes(legacy).contains(uint32_t(PassId::aerial_perspective_froxel_integrate)), "the legacy haze integrates");
  expect(passes(v3).contains(uint32_t(PassId::haze_v3_lit_medium)), "v3 lights its medium");
  expect(!passes(v3).contains(uint32_t(PassId::aerial_perspective_froxel_integrate)), "v3 has its own integration");

  // Each feature adds what it visits, and nothing once switched off again.
  for (uint32_t i = 0; i < uint32_t(Feature::Count); ++i) {
    auto s = v3;
    turnOn(Feature(i), s);
    expect(featureOn(Feature(i), s), "a feature turned on is on");
    const auto all = passes(s);
    visitFeaturePasses(Feature(i), s, [&](PassId pass) {
      expect(all.contains(uint32_t(pass)), "a feature's passes are needed");
      expect(!passes(v3).contains(uint32_t(pass)), "a feature's passes are its own");
    });
    switchOff(Feature(i), s);
    expect(!featureOn(Feature(i), s), "a feature switched off is off");
  }

  // The sky's own shaders follow the features that need something of them.
  for (uint32_t i = 0; i < uint32_t(Feature::Count); ++i) {
    auto s = v3;
    turnOn(Feature(i), s);
    const bool tables = s.hazeFogLightTable || s.hazeRollNoiseTexture || s.hazeSkyFogLut;
    expect(hazeVariant(s) == (s.hazeCloudFogShortcut ? 3u : tables ? 2u : 1u), "the haze shaders' build");
    s.hazeMode = 0;
    expect(hazeVariant(s) == 0, "the legacy haze has one build");
  }

  // Every pass is reachable: together these settings name the whole table.
  std::set<uint32_t> reached;
  for (int fast = 0; fast < 2; ++fast)
    for (int roll = 0; roll < 2; ++roll)
      for (int table = 0; table < 2; ++table)
        for (int mode = 0; mode < 3; ++mode)
          for (int profiling : {0, 9}) {
            numos::Settings s;
            for (uint32_t i = 0; i < uint32_t(Feature::Count); ++i)
              turnOn(Feature(i), s);
            s.hazeRollNoiseTexture = roll;
            s.hazeFogLightTable = table;
            s.cloudPerformancePreset = fast;
            s.cloudQuarterMarchSchedule = 2;
            s.cloudProfilingMode = profiling;
            s.hazeMode = mode;
            reached.merge(passes(s));
          }
  expect(reached.size() == numos::passCount(), "every NUMOS pass is needed by some settings");

  // While passes compile, the frame draws with what there is.
  numos::Settings drawn;
  auto none = [](uint32_t) { return false; };
  auto all = [](uint32_t) { return true; };
  auto either = [](bool) { return true; };
  expect(!drawableSettings(legacy, none, either, drawn), "nothing compiled draws nothing");
  expect(drawableSettings(v3, all, either, drawn) && drawn.hazeMode == 1, "all compiled draws what is wanted");
  auto wanted = v3;
  for (uint32_t i = 0; i < uint32_t(Feature::Count); ++i)
    turnOn(Feature(i), wanted);
  const auto plain = passes(v3), old = passes(legacy);
  expect(drawableSettings(
             wanted, [&](uint32_t pass) { return plain.contains(pass); }, either, drawn) &&
             drawn.hazeMode == 1 && !drawn.hazeFogLightTable && drawn.hazeFarSunInterval == 1 &&
             drawn.cloudMarchRate == 0,
         "features wait for their passes");
  expect(drawableSettings(
             wanted, [&](uint32_t pass) { return old.contains(pass); }, either, drawn) &&
             drawn.hazeMode == 0,
         "the legacy haze stands in for v3");
  expect(drawableSettings(
             legacy, [&](uint32_t pass) { return plain.contains(pass); }, either, drawn) &&
             drawn.hazeMode == 1,
         "v3 stands in for the legacy haze");
  auto reference = v3;
  reference.hazeMode = 2;
  expect(drawableSettings(
             reference, [&](uint32_t pass) { return plain.contains(pass); }, either, drawn) &&
             drawn.hazeMode == 1,
         "v3 stands in for the reference");
  expect(drawableSettings(
             v3, all, [](bool v3) { return !v3; }, drawn) &&
             drawn.hazeMode == 0,
         "the legacy haze stands in while v3's composite compiles");
  expect(!drawableSettings(v3, all, [](bool) { return false; }, drawn), "no composite draws nothing");
  if (!failures)
    std::puts("sky passes: passed");
  return failures ? 1 : 0;
}
