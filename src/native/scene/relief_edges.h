// Edited height maps of SCCR displacement (docs/features/sccr-displacement.md,
// "Edited height maps"): steep edges widened into slopes, and the grooves of
// steep sides evened out, before the cones are made.
// Adapted from Remix Plus (RemixProjGroup/dxvk-remix) at 6c07677fd38, by
// TommyCreo21: src/dxvk/shaders/rtx/pass/pom_cone/pom_cone_copy.comp.slang and
// src/dxvk/rtx_render/rtx_fork_pom_cone_map.cpp (MIT; LICENSE-sccr.txt).
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace remix::scene::relief {
  // rtx.displacement.coneMap.soften*, smooth* and what a height map's depth is
  // multiplied with where it is drawn (displacementFactor and world-unit depth).
  struct Edges {
    bool soften = false;
    float maxAngle = 35, minHeight = 0, curve = .7f, cut = 0; // degrees; heights 0..1
    bool smooth = false;
    float smoothAngle = 12;
    uint32_t smoothRadius = 8; // texels
    float inScale = 1, outScale = 1;
    bool any() const { return soften || smooth; }
    bool operator==(const Edges &) const = default;
  };
  // The edits of one map. All heights are the map's own, 0..1.
  struct EdgeParams {
    float step = 0; // the greatest change per texel at maxAngle; 0: edges are kept
    float curve = 1, minHeight = 0, cut = 0;
    uint32_t radius = 0; // texels an edge reaches
    float slope = 0;     // the change per texel of a side at smoothAngle; 0: sides are kept
    uint32_t smoothRadius = 0;
    bool any() const { return step > 0 || slope > 0; }
    bool operator==(const EdgeParams &) const = default;
  };
  // The edits' angles are those of the relief as drawn: `depth` is its whole
  // depth in texture widths. Nothing without a depth.
  EdgeParams edgeParams(const Edges &edges, float depth, uint32_t width, uint32_t height);
  // What an edge drops `texels` away from it, 0..1.
  float edgeDrop(const EdgeParams &params, uint32_t texels);

  // Runs body(0) .. body(count - 1), in any order.
  using Rows = std::function<void(size_t count, const std::function<void(size_t)> &body)>;
  // Edits a map's heights (row by row; the map tiles).
  void editEdges(std::vector<float> &heights, uint32_t width, uint32_t height, const EdgeParams &params,
                 const Rows &rows);
  // The next mip level: means of 2x2 texels.
  std::vector<float> halveHeights(const std::vector<float> &heights, uint32_t width, uint32_t height);
} // namespace remix::scene::relief
