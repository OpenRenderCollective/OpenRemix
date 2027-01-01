// The path tracer's sunlight through the v3 fog (sky/fog_shadow.h) against
// the fog's column added up step by step, and the numbers' packing.
#include "sky/fog_shadow.h"
#include <cstdio>

using namespace remix::sky;

namespace {
  int failures = 0;
  void expect(bool condition, const char *what) {
    if (!condition) {
      std::fprintf(stderr, "FAILED: %s\n", what);
      ++failures;
    }
  }

  float unpackHalf(uint32_t bits) {
    const uint32_t exponent = bits >> 10 & 31, fraction = bits & 1023;
    return exponent ? std::ldexp(1 + fraction / 1024.f, int(exponent) - 15) : std::ldexp(float(fraction), -24);
  }

  // NUMOS's fog at a height over the ground level (hazeFogExtinctionAt).
  double extinction(const numos::AtmosphereArgs &args, double km) {
    return args.fogExtinctionPerKm * std::exp(-(std::max(km, 0.) - args.fogBaseAltitudeKm) / args.fogScaleHeightKm);
  }
} // namespace

int main() {
  numos::AtmosphereArgs args{};
  args.apHazeMode = 1;
  args.apFroxelSizeX = 160;
  args.fogExtinctionPerKm = 12;
  args.fogScaleHeightKm = .08f;
  args.fogBaseAltitudeKm = .01f;
  args.apWorldUnitsPerKm = 70000;
  args.apCameraAltitudeKm = .03f;
  args.cameraPosition = {1000, -2000, 5100};

  for (const bool zUp : {false, true})
    for (const bool flip : {false, true})
      for (const float climb : {.05f, .4f, 1.f}) {
        args.flipUpAxis = flip;
        const float sign = flip ? -1.f : 1.f, side = std::sqrt(1 - climb * climb);
        float direction[3] = {side, 0, 0};
        direction[zUp ? 2 : 1] = -sign * climb;
        const auto shadow = fogShadow(args, direction, zUp);
        const float camera = zUp ? args.cameraPosition.z : args.cameraPosition.y;
        for (const double km : {-.02, 0., .01, .05, .2}) {
          const float up = camera + sign * float(km - args.apCameraAltitudeKm) * args.apWorldUnitsPerKm;
          double column = 0;
          constexpr double step = 1e-4;
          for (double along = step / 2; along < 2 / climb; along += step)
            column += extinction(args, km + along * climb) * step;
          expect(std::abs(shadow.opticalDepth(up) - column) < 1e-3 * column + 1e-3, "the column toward the sun");
        }
      }

  float down[3] = {0, 0, -1};
  args.flipUpAxis = false;
  args.hazeInterior = 1;
  expect(fogShadow(args, down, true).depth == 0, "a room's fog is not the open air's");
  args.hazeInterior = 0;
  args.apHazeMode = 0;
  expect(fogShadow(args, down, true).depth == 0, "the legacy haze has no such shadow");
  args.apHazeMode = 1;
  float rising[3] = {1, 0, .01f};
  expect(fogShadow(args, rising, true).depth == 65504, "a light under the horizon is hidden");

  expect(halfBits(0) == 0 && halfBits(1) == 0x3c00 && halfBits(65504) == 0x7bff && halfBits(1e9f) == 0x7bff &&
             halfBits(1.99999f) == 0x4000,
         "half floats");
  for (float value = 1e-6f; value < 6e4f; value *= 1.37f)
    expect(std::abs(unpackHalf(halfBits(value)) - value) <= std::max(value * 5e-4f, 3.1e-8f), "half precision");
  uint32_t config[4] = {7, 4, 0, 0};
  const auto shadow = fogShadow(args, down, true);
  packFogShadow(shadow, config);
  float ground;
  std::memcpy(&ground, &config[2], sizeof(ground));
  expect(config[0] == 7 && (config[1] & 0xffff) == 4 && config[1] >> 16 == halfBits(shadow.depth) &&
             ground == shadow.ground,
         "packed beside the clouds' shadow");
  if (!failures)
    std::puts("sky fog shadow: passed");
  return failures ? 1 : 0;
}
