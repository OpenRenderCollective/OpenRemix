#include "postfx/meter.h"
#include "postfx/options.h"
#include "runtime/settings.h"
#include <cstdio>
#include <cstdlib>
#include <limits>
using namespace remix;
using namespace remix::postfx;
void require(bool value, const char *message) {
  if (!value) {
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
  }
}
int main() {
  TraceOptions trace;
  trace.exposure = .73f;
  trace.bloom = true;
  trace.contrast = true;
  const auto tracedPost = postfx::settings(trace);
  require(tracedPost.exposure == trace.exposure && tracedPost.bloom && tracedPost.contrast &&
              tracedPost.autoExposureMinEv == trace.autoExposureMinEv &&
              tracedPost.bloomRadius == trace.bloomRadius && tracedPost.contrastAmount == trace.contrastAmount,
          "Shared post-processing preserves path-traced exposure and effects");
  forward::Options forward;
  forward.exposure = .25f;
  forward.autoExposureTarget = .31f;
  forward.autoExposureSpeed = 3;
  forward.autoExposureCentre = .5f;
  forward.autoExposureMinEv = -7;
  forward.autoExposureMaxEv = 2;
  const auto forwardPost = postfx::settings(forward);
  require(forwardPost.exposure == forward.exposure && forwardPost.autoExposure == forward.autoExposure &&
              forwardPost.autoExposureTarget == .31f && forwardPost.autoExposureSpeed == 3 &&
              forwardPost.autoExposureCentre == .5f && forwardPost.autoExposureMinEv == -7 &&
              forwardPost.autoExposureMaxEv == 2 && !forwardPost.bloom && !forwardPost.contrast,
          "Forward post-processing uses its own controls without inheriting path-tracer effects");
  for (float albedo : {.05f, .18f, .9f}) {
    Meter m;
    m.sample({albedo, albedo, albedo}, {albedo, albedo, albedo}, 0, 0, {1, 1}, .75);
    require(std::abs(std::exp(m.logSum / m.weightSum) - .18) < 1e-6, "Surface color changed illumination meter");
  }
  Meter red, blue, green;
  red.sample({3, 0, 0}, {1, 1, 1}, 0, 0, {1, 1}, 0);
  blue.sample({0, 0, 3}, {1, 1, 1}, 0, 0, {1, 1}, 0);
  green.sample({0, 3, 0}, {1, 1, 1}, 0, 0, {1, 1}, 0);
  require(red.logSum == blue.logSum && red.logSum == green.logSum, "Colored lights have unequal weight");
  Meter m;
  m.sample({NAN, 1, 1}, {1, 1, 1}, 0, 0, {1, 1}, 0);
  m.sample({1, 1, 1}, {INFINITY, 1, 1}, 0, 0, {1, 1}, 0);
  Exposure e;
  e.resolve(m, .2, -16, 2, 1);
  require(e.current == 1 && !e.initialized, "Invalid samples initialized meter");
  m.sample({0, 0, 0}, {0, 0, 0}, 0, 0, {1, 1}, 0);
  e.resolve(m, .2, -16, 2, 0);
  require(e.current == 4 && e.limit == 1, "First exposure did not snap to +2 EV limit");
  Meter bright;
  bright.sample({1e9, 1e9, 1e9}, {1, 1, 1}, 0, 0, {1, 1}, 0);
  e.resolve(bright, .2, -16, 2, 1);
  require(e.current == std::exp2(-16.f) && e.limit == -1, "Minimum exposure limit");
  e.resolve({}, .2, -16, 2, 1, true);
  require(e.current == std::exp2(-16.f), "Invalid frame lost previous exposure");
  e.resolve(m, .2, -16, 2, 0);
  require(e.current == 4, "Invalid reset did not defer snap until a valid frame");
  // Day and night: one unit of radiance is 7768 cd/m2 with the NUMOS sky.
  {
    const float unit = 7768;
    const auto shown = [&](float candelas, float stops, float calibration) {
      Meter frame;
      const float radiance = candelas / unit;
      frame.sample({radiance, radiance, radiance}, {.18f, .18f, .18f}, 0, 0, {1, 1}, 0, meterFloor(.2f, 16));
      Exposure exposure;
      exposure.resolve(frame, .2f, -16, 16, 1, true, stops, calibration);
      return exposure.current * radiance;
    };
    require(std::abs(shown(5000, -2, unit) - .2f) < 1e-3f && std::abs(shown(.05f, -2, unit) - .05f) < 1e-3f,
            "A day shows at the target, a night the setting's stops below it");
    require(std::abs(shown(.05f, -2, 0) - .2f) < 1e-3f && std::abs(shown(.05f, 0, unit) - .2f) < 1e-3f,
            "Without a calibration or a night setting nothing depends on the hour");
    float last = 0;
    for (float candelas = .01f; candelas < 20000; candelas *= 1.5f) {
      const float now = shown(candelas, -2, unit);
      require(now >= last - 1e-4f, "A brighter scene never shows darker");
      last = now;
    }
    require(skyWeight(.5f, unit, 1) == 1 && std::abs(skyWeight(1e-6f, unit, 1) - .02f) < 1e-6f &&
                skyWeight(1e-6f, 0, .5f) == .5f,
            "A night sky hardly counts, a day sky as set");
    require(meterFloor(.2f, 3.1f) == 1e-4f && meterFloor(.2f, 16) < 1e-6f, "The floor follows the highest exposure");
    // A view with nearly no scene in it keeps the exposure.
    Exposure held{2, 2, 1, 0};
    Meter little;
    little.sample({9, 9, 9}, {1, 1, 1}, 50, 50, {101, 101}, 0);
    held.resolve(little, .2f, -16, 2, 1, false, 0, 0, fullWeight({101, 101}, 0));
    require(held.current == 2, "A sliver of scene does not move the exposure");
    held.resolve(little, .2f, -16, 2, 1, true, 0, 0, fullWeight({101, 101}, 0));
    require(held.current < 1, "but starts it");
    double whole = 0;
    Meter frame;
    for (unsigned y = 0; y < 90; ++y)
      for (unsigned x = 0; x < 160; ++x)
        frame.sample({1, 1, 1}, {1, 1, 1}, x, y, {160, 90}, .75f);
    whole = frame.weightSum;
    require(std::abs(fullWeight({160, 90}, .75f) / whole - 1) < .01, "Weight of a whole frame");
  }
  for (unsigned fps : {24, 30, 60, 144, 240}) {
    Exposure a{1, 1, 1, 0};
    for (unsigned i = 0; i < fps * 2; ++i)
      a.resolve(m, .2, -16, 2, adaptation(1.f / fps, 2));
    require(std::abs(a.current - (4 - 3 * std::exp(-4.f))) < 2e-5, "Frame-rate dependent adaptation");
  }
  require(adaptation(10, 2) == adaptation(.25, 2), "Elapsed time cap");
  Meter centre, edge;
  centre.sample({1, 1, 1}, {1, 1, 1}, 100, 50, {201, 101}, 1);
  edge.sample({1, 1, 1}, {1, 1, 1}, 0, 50, {201, 101}, 1);
  require(centre.weightSum == 1 && edge.weightSum == 0, "Aspect-correct center weighting");
  require(pyramid({1920, 1080}).size() == 8 && pyramid({3840, 2160}).size() == 9, "Resolution-scaled pyramid depth");
  for (Size size : {Size{0, 0}, Size{1, 1}, Size{3, 7}, Size{17, 19}, Size{65535, 65535}}) {
    auto p = pyramid(size);
    require(p.size() >= 1 && p.size() <= 12, "Pyramid bounds");
    for (auto level : p)
      require(level.width && level.height, "Zero dimension pyramid");
  }
  config::Settings defaults, parsed;
  require(defaults.trace.autoExposure && defaults.trace.bloom && defaults.trace.autoExposureMaxEv == 3.1f &&
              defaults.trace.exposure == .98f && defaults.trace.bloomIntensity == .01f &&
              defaults.trace.bloomRadius == .85f,
          "New defaults");
  config::UnknownSettings unknown;
  std::vector<std::string> warnings;
  std::string error;
  require(config::parse("profile.version=1\n", parsed, unknown, warnings, error) && parsed == defaults,
      "Legacy profiles default effects on");
  for (const char *key :
       {"autoExposure", "bloom", "exposure", "autoExposureTarget", "autoExposureSpeed", "autoExposureCentre",
        "autoExposureMinEv", "autoExposureMaxEv", "bloomIntensity", "bloomRadius"}) {
    auto full = std::string("rtx.native.pathtrace.") + key;
    require(config::set(parsed, full, "nan") == config::SetResult::Invalid, "Nonfinite configuration accepted");
    require(config::set(parsed, full, "100") == config::SetResult::Invalid, "Out of range accepted");
  }
  for (const auto &[key, low, high] : std::vector<std::array<const char *, 3>>{{"exposure", "0.05", "8"},
                                                                               {"autoExposureTarget", "0.02", "0.6"},
                                                                               {"autoExposureSpeed", "0.1", "16"},
                                                                               {"autoExposureCentre", "0", "1"},
                                                                               {"autoExposureMinEv", "-24", "0"},
                                                                               {"autoExposureMaxEv", "0", "24"},
                                                                               {"autoExposureNightStops", "-8", "4"},
                                                                               {"autoExposureSky", "0", "1"},
                                                                               {"emissiveDisplayLevel", "0", "64"},
                                                                               {"bloomIntensity", "0", "1"},
                                                                               {"bloomRadius", "0", "1"}}) {
    auto full = std::string("rtx.native.pathtrace.") + key;
    require(config::set(parsed, full, low) == config::SetResult::Success &&
            config::set(parsed, full, high) == config::SetResult::Success,
            "Float range endpoint rejected");
  }
  require(config::set(parsed, "rtx.native.pathtrace.autoExposure", "false") == config::SetResult::Success &&
              config::set(parsed, "rtx.native.pathtrace.bloom", "false") == config::SetResult::Success,
          "Boolean aliases");
  // Motion blur (postfx/motion_blur.h): off unless asked for.
  require(!defaults.trace.motionBlur && !defaults.trace.motionBlurViewModelOnly &&
              defaults.trace.motionBlurShutter == .5f && defaults.trace.motionBlurSamples == 12,
          "Motion blur defaults");
  require(config::set(parsed, "rtx.native.pathtrace.motionBlur", "true") == config::SetResult::Success &&
              config::set(parsed, "rtx.native.pathtrace.motionBlurViewModelOnly", "1") == config::SetResult::Success &&
              config::set(parsed, "rtx.native.pathtrace.motionBlurShutter", "1") == config::SetResult::Success &&
              config::set(parsed, "rtx.native.pathtrace.motionBlurSamples", "64") == config::SetResult::Success &&
              parsed.trace.motionBlur && parsed.trace.motionBlurViewModelOnly && parsed.trace.motionBlurShutter == 1 &&
              parsed.trace.motionBlurSamples == 64,
          "Motion blur keys");
  require(config::set(parsed, "rtx.native.pathtrace.motionBlurShutter", "1.5") == config::SetResult::Invalid &&
              config::set(parsed, "rtx.native.pathtrace.motionBlurShutter", "nan") == config::SetResult::Invalid &&
              config::set(parsed, "rtx.native.pathtrace.motionBlurSamples", "2") == config::SetResult::Invalid,
          "Motion blur range");
  config::Settings roundtrip;
  require(config::parse(config::serialize(parsed), roundtrip, unknown, warnings, error) && parsed == roundtrip,
          "Post-processing profile roundtrip");
  std::puts("Post-processing CPU tests passed");
}
