#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace remix::postfx {
  struct Size {
    uint32_t width, height;
    bool operator==(const Size &) const = default;
  };
  inline std::vector<Size> pyramid(Size size) {
    unsigned levels = 1;
    for (unsigned n = std::min(size.width, size.height) / 8; n > 1 && levels < 12; n /= 2)
      ++levels;
    std::vector<Size> result;
    for (unsigned i = 0; i < levels; ++i) {
      size = {std::max(size.width / 2, 1u), std::max(size.height / 2, 1u)};
      result.push_back(size);
    }
    return result;
  }
  inline float adaptation(float seconds, float rate) { return -std::expm1(-std::clamp(seconds, 0.f, .25f) * rate); }
  // The meter's rules shared with shaders/postfx.comp. `candelas`: the
  // luminance in cd/m2 of one unit of frame radiance, 0 where the renderer
  // does not know it (then nothing depends on whether it is day or night).
  // 1 at and below EV100 4 (a street at night), 0 from EV100 12 up (an overcast
  // day), linear in stops between: a tunnel or a dusk lies on the way.
  inline float nightShare(float mean, float candelas) {
    if (!(candelas > 0))
      return 0;
    return 1 - std::clamp((std::log2(std::max(mean * candelas, 1e-12f) * 8) - 4) / 8, 0.f, 1.f);
  }
  // A sky pixel's weight: the setting's by day, falling to a trace for a sky
  // darker than dusk (800 to 80 cd/m2). A black sky says nothing about how
  // bright a lit street is; the trace lets a view of sky alone be metered.
  inline float skyWeight(float luminance, float candelas, float share) {
    share = std::clamp(share, 0.f, 1.f);
    if (candelas > 0) {
      const float t = std::clamp(std::log2(std::max(luminance * candelas, 1e-12f) / 80) / std::log2(10.f), 0.f, 1.f);
      share *= .02f + .98f * t * t * (3 - 2 * t);
    }
    return share;
  }
  // The darkest radiance the meter tells apart: 1e-4, or lower where the
  // highest exposure allowed reaches further down.
  inline float meterFloor(float middle, float maxEv) { return std::min(1e-4f, middle * std::exp2(-maxEv) / 16); }
  // The weight of a frame that is scene from edge to edge.
  inline float fullWeight(Size size, float centre) {
    constexpr int n = 16;
    double sum = 0;
    for (int y = 0; y < n; ++y)
      for (int x = 0; x < n; ++x) {
        const double dx = ((2. * x + 1) / n - 1) * size.width / std::max(size.height, 1u), dy = (2. * y + 1) / n - 1;
        const double r = std::min(std::hypot(dx, dy), 1.);
        sum += 1 - std::clamp(centre, 0.f, 1.f) * r * r * (3 - 2 * r);
      }
    return float(sum / (n * n) * size.width * size.height);
  }
  struct Meter {
    double logSum = 0, weightSum = 0;
    void sample(std::array<float, 3> radiance, std::array<float, 3> albedo, unsigned x, unsigned y, Size size,
                float centre, float floor = 1e-4f) {
      double average = 0;
      for (unsigned i = 0; i < 3; ++i) {
        if (!std::isfinite(radiance[i]) || !std::isfinite(albedo[i]))
          return;
        average += std::max(radiance[i], 0.f) * .18 / std::max(albedo[i], .05f) / 3;
      }
      const double dx = (2. * (x + .5) - size.width) / size.height;
      const double dy = (2. * (y + .5) - size.height) / size.height;
      const double r = std::clamp(std::hypot(dx, dy), 0., 1.);
      const double weight = 1 - std::clamp(centre, 0.f, 1.f) * r * r * (3 - 2 * r);
      logSum += weight * std::log(std::max(average, double(floor)));
      weightSum += weight;
    }
  };
  struct Exposure {
    // GPU scene-radiance metering uses initialized=2 for retained empty frames;
    // history remains valid, but there is no current sample to adapt toward.
    float current = 1, target = 1, initialized = 0, limit = 0;
    void resolve(const Meter &meter, float middle, float minEv, float maxEv, float blend, bool reset = false,
                 float nightStops = 0, float candelas = 0, float full = 0) {
      if (!(meter.weightSum > 0) || !std::isfinite(meter.logSum)) {
        if (reset)
          initialized = 0;
        return;
      }
      // Too little of the picture is scene to judge by: keep what is there.
      if (initialized && !reset && meter.weightSum < .05 * full)
        return;
      const float mean = std::max(float(std::exp(meter.logSum / meter.weightSum)), meterFloor(middle, maxEv));
      const float wanted = middle * std::exp2(nightStops * nightShare(mean, candelas)) / mean;
      target = std::clamp(wanted, std::exp2(minEv), std::exp2(maxEv));
      limit = wanted < target ? -1 : wanted > target ? 1 : 0;
      current += (target - current) * (initialized && !reset ? blend : 1);
      initialized = 1;
    }
  };
} // namespace remix::postfx
