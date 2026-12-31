#pragma once
// remixapi_MaterialHexTilingEXT as the shaders read it (hex_tiling.glsl;
// docs/features/hex-tiling.md).
#include "scene/types.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace remix::scene {
  // Bits 0-15: cells per repeat of the texture, in 1/2048; 16-22: blend
  // sharpness; 23: set, so that the word is no denormal where a record holds it
  // as a float; 24-28: half the height influence; 29: turned cells; 30: the
  // normal map alone. 0: off.
  // A water or glass body tiles its normal map only: shadow rays read its
  // colour untiled. Not for textures that hold several images (sprite sheets)
  // or are not repeated, nor where another effect reads the albedo its own way.
  inline uint32_t hexFields(const Material &m) {
    const auto &hex = m.hexTiling;
    if (hex.cellSize <= 0 || m.fps > 0 || m.rows * m.columns > 1 || m.wrapU != 1 || m.wrapV != 1 || m.gradient ||
        m.portalRim || m.solidEnergy || m.blendModulation || m.colorModulation || m.emissionTexture || m.normalFlow)
      return 0;
    const auto field = [](float v, float low, float high) { return uint32_t(std::lround(std::clamp(v, low, high))); };
    return field(2048 / std::clamp(hex.cellSize, .05f, 16.f), 1, 65535) | field(hex.sharpness, 1, 64) << 16 | 1u << 23 |
           (m.transmission ? 1u << 30 : field(hex.heightInfluence * .5f, 0, 31) << 24) | uint32_t(hex.rotate) << 29;
  }
  // Whether a surface's cells show: not with an alpha test, blending or as a
  // decal, where what a ray or the raster tests for coverage reads the untiled
  // map. Water and glass are drawn blended, but only their normals are tiled.
  inline bool hexShown(uint32_t compare, bool blended, bool decal, bool transmission) {
    return compare == 7 && !decal && (!blended || transmission);
  }
} // namespace remix::scene
