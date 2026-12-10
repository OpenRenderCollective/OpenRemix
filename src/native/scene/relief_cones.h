// Cone maps of SCCR displacement (docs/features/sccr-displacement.md): the
// relaxed cone ratio of every texel of a height map, on the CPU.
// Adapted from Remix Plus (RemixProjGroup/dxvk-remix) at 8086a7a1528:
// src/dxvk/shaders/rtx/pass/pom_cone/pom_cone_{generate,coarse}.comp.slang and
// their CPU copies in tests/rtx/unit/test_pom_cone_map.cpp (MIT;
// LICENSE-sccr.txt).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace remix::scene::relief {
  // Depths (1 - height) of a height map, row by row; lookups wrap, as
  // textures tile.
  struct DepthField {
    uint32_t width = 0, height = 0;
    std::vector<float> depth;
    float at(int x, int y) const {
      const int w = int(width), h = int(height);
      const int wx = ((x % w) + w) % w, wy = ((y % h) + h) % h;
      return depth[size_t(wy) * width + size_t(wx)];
    }
  };
  // The max-height pyramid as least depths: level 0 is the field, every
  // further level the least of the 2x2 texels under it.
  std::vector<DepthField> maxPyramid(const DepthField &field, uint32_t levels);

  // The most pyramid cells and texels the hierarchical search refines
  // (Remix Plus's POM_CONE_MAX_VISITS): past it a cell's bound is taken as
  // is, which only narrows the cone.
  constexpr int maxVisits = 2048;
  // Non-power-of-two maps bound everything outside their window by its
  // distance alone, weak for a small window: theirs is at least this wide.
  constexpr uint32_t minWindowRadius = 8;
  // Coarse cones (one conservative cone per cell): cells of at least 2^3
  // texels, at most 2^8 cells a side, compared over a ring of 3 cells.
  constexpr uint32_t coarseMinShift = 3, coarseMaxCellsLog2 = 8;
  constexpr int coarseRing = 3;
  // Maps of one 64x64 tile or less get no coarse cones (Remix Plus builds
  // their full cones within a frame anyway).
  constexpr uint32_t coarseMinWidth = 65;

  // The generator's settings for a map (Remix Plus's generationParams):
  // square power-of-two maps get the whole pyramid (farLevels = log2 width)
  // and the hierarchical search, and a near field only with a ray walk;
  // other maps keep a window of at least minWindowRadius. nearRadius is
  // clamped to 1..32, raySteps to 0..64.
  struct GenerationParams {
    uint32_t nearRadius = 0, raySteps = 0, farLevels = 0;
    bool operator==(const GenerationParams &) const = default;
  };
  GenerationParams generationParams(uint32_t width, uint32_t height, uint32_t nearRadius, uint32_t raySteps);

  // The relaxed cone ratio (UV per unit of depth, at most 1) of texel
  // (x, y), before quantisation. pyramid[0] is the field and, with
  // farLevels, pyramid[farLevels] is 1x1. reads (optional) counts texels and
  // cells read.
  float coneRatio(const std::vector<DepthField> &pyramid, const GenerationParams &params, int x, int y,
                  uint64_t *reads = nullptr, int visits = maxVisits);
  // Whether a map gets coarse cones: square, a power of two, wider than one
  // tile.
  bool coarseCones(uint32_t width, uint32_t height);
  // One conservative cone per cell of 2^shift texels, for every texel of the
  // cell (Remix Plus's pom_cone_coarse.comp.slang); empty without
  // coarseCones.
  std::vector<float> coarseRatios(const DepthField &field);
  // The same with cells of 2^shift texels on any square power-of-two field
  // (tests).
  std::vector<float> coarseRatios(const DepthField &field, uint32_t shift);
  // What G stores: sqrt of the ratio, rounded down to steps of 1/levels
  // (255 for 8-bit G), so the cone read back (G squared) never exceeds it.
  inline float storedCone(float ratio, float levels = 255) {
    return std::floor(std::sqrt(std::clamp(ratio, 0.f, 1.f)) * levels) / levels;
  }
} // namespace remix::scene::relief
