#pragma once
#include <numos/renderer.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

// What NUMOS's v3 fog leaves of a distant light's beam on its way to a point
// (numosHazeLightTransmittance, numos_host.slangh), in the few numbers the
// path tracer's GLSL works it out from. Tested in tests/sky/fog_shadow.cpp.
namespace remix::sky {
  // The fog is an exponential layer over the ground level, and as dense below
  // that as at it. Its column toward the light is depth * exp(-x) above the
  // ground level and depth * (1 - x) below, x = (up coordinate - ground) * falloff.
  struct FogShadow {
    float depth = 0;   // optical depth from the ground level toward the light (0: no fog)
    float ground = 0;  // the ground level's coordinate on the world's up axis
    float falloff = 0; // per world unit; negative where the world's up axis points down
    float opticalDepth(float up) const {
      const float x = (up - ground) * falloff;
      return depth * (x > 0 ? std::exp(-x) : 1 - x);
    }
  };

  // For a light whose beam travels along `direction` (unit length, world).
  inline FogShadow fogShadow(const numos::AtmosphereArgs &args, const float direction[3], bool zUp) {
    if (args.apHazeMode == 0 || args.apFroxelSizeX == 0 || args.hazeInterior != 0 || args.hazeTestMedium != 0 ||
        !(args.fogExtinctionPerKm > 0) || !(args.fogScaleHeightKm > 0) || !(args.apWorldUnitsPerKm > 0))
      return {};
    const float sign = args.flipUpAxis ? -1.f : 1.f;
    const float climb = -sign * (zUp ? direction[2] : direction[1]);
    // As far as NUMOS follows a ray that leaves the fog (kHazeInfiniteKm).
    constexpr float infiniteKm = 2000;
    // The largest value the shader's half float holds: dark at any height near the fog.
    constexpr float most = 65504;
    float depth = most;
    if (climb > 1e-6f)
      depth = args.fogExtinctionPerKm * std::exp(args.fogBaseAltitudeKm / args.fogScaleHeightKm) *
              args.fogScaleHeightKm / climb * (1 - std::exp(-infiniteKm * climb / args.fogScaleHeightKm));
    FogShadow shadow;
    shadow.depth = std::isfinite(depth) ? std::clamp(depth, 0.f, most) : most;
    const float camera = zUp ? args.cameraPosition.z : args.cameraPosition.y;
    shadow.ground = camera - sign * args.apCameraAltitudeKm * args.apWorldUnitsPerKm;
    shadow.falloff = sign / (args.fogScaleHeightKm * args.apWorldUnitsPerKm);
    return shadow;
  }

  // A positive value as a half float's bits (at most 65504; tiny ones become 0).
  inline uint32_t halfBits(float value) {
    if (!(value > 0))
      return 0;
    int exponent;
    const float fraction = std::frexp(std::min(value, 65504.f), &exponent); // [0.5, 1) * 2^exponent
    if (exponent < -13)
      return uint32_t(std::lround(std::ldexp(value, 24)));
    return (uint32_t(exponent + 14) << 10) + uint32_t(std::lround((fraction * 2 - 1) * 1024));
  }

  // Into Frame::cloudShadowConfig beside the cloud shadow's slices (scene.glsl fogSunlight).
  inline void packFogShadow(const FogShadow &shadow, uint32_t (&config)[4]) {
    config[1] = (config[1] & 0xffffu) | halfBits(shadow.depth) << 16;
    std::memcpy(&config[2], &shadow.ground, sizeof(float));
    std::memcpy(&config[3], &shadow.falloff, sizeof(float));
  }
} // namespace remix::sky
