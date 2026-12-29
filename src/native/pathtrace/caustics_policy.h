#pragma once
#include "pathtrace/tlas_policy.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <vector>

// The sun's caustic maps (caustics.cpp): which glass bodies get one of the
// tiles, and how a tile lies across the sun's light.
namespace remix::trace {
  // What a quality setting spends (rtx.native.pathtrace.causticsQuality): bodies
  // that get a tile, tiles traced a frame, rays a side of a settled and of a
  // changing one (whole groups of 64), tiles of all directions.
  struct CausticBudget {
    uint32_t bodies = 16, updates = 4, grid = 64, denseGrid = 256, mirrors = 8;
  };
  inline CausticBudget causticBudget(uint32_t quality) {
    return quality == 0 ? CausticBudget{4, 2, 48, 160, 4} : quality == 1 ? CausticBudget{} : CausticBudget{16, 4, 96, 384, 8};
  }
  struct CausticTile {
    static constexpr uint32_t limit = 16, updates = 4, size = 192;
    // After the glass bodies' tiles come those of all directions from a body
    // (caustics.glsl causticOctahedron), for the light it reflects and, of
    // glass, what it bends past its first tile.
    static constexpr uint32_t mirrorLimit = 8, mirrorSize = 512, total = limit + mirrorLimit;
    // Frames a settled tile averages, and at most what one that changed keeps.
    static constexpr uint32_t history = 64, changedHistory = 3;
    // The tile's half side over the body's: focused light lands beside it too.
    static constexpr float reach = 2;
    bool used = false;
    InstanceInput::Caustic kind = InstanceInput::Caustic::Refracts;
    uint64_t id = 0, boundsRevision = 0, look = 0;
    uint32_t sub = 0, first = 0, count = 0, samples = 0;
    scene::Matrix model = scene::identity();
    std::array<float, 3> center{};
    float radius = 0, round = 0;
    uint32_t traced = 0;  // updates so far
    uint64_t updated = 0; // the frame its last update was in
  };
  struct CausticCandidate {
    const InstanceInput *input = nullptr;
    std::array<float, 3> center{};
    float radius = 0, round = 0, score = 0;
    float weight = 1; // of its size, in the choice of bodies
  };

  // The body's bounding sphere in the world; a zero radius if it has none.
  inline CausticCandidate causticCandidate(const InstanceInput &input) {
    CausticCandidate c{&input};
    const auto &m = input.model;
    const auto &b = input.causticBounds;
    float scale = 0, least = 1e30f;
    for (int r = 0; r < 3; ++r)
      c.center[r] =
          m[r] * .5f * (b[0] + b[3]) + m[4 + r] * .5f * (b[1] + b[4]) + m[8 + r] * .5f * (b[2] + b[5]) + m[12 + r];
    for (int k = 0; k < 3; ++k) {
      const float axis = std::hypot(m[k * 4], m[k * 4 + 1], m[k * 4 + 2]);
      scale = std::max(scale, axis);
      least = std::min(least, axis);
    }
    c.radius = input.causticRadius * scale;
    c.round = least > .95f * scale ? input.causticRound : 0; // (a stretched ball is none)
    if (!std::isfinite(c.radius + c.center[0] + c.center[1] + c.center[2]))
      c.radius = 0;
    return c;
  }

  // Gives the tiles to the bodies that look largest from the eye. A body with
  // a tile keeps it against one that looks up to a quarter larger, and keeps
  // the same tile, so its history stays its own. Lengths in world units.
  inline void selectCausticTiles(std::vector<CausticCandidate> &candidates, const float eye[3], float largest,
                                 float farthest, std::span<CausticTile> tiles, size_t limit = CausticTile::limit) {
    limit = std::min(limit, tiles.size());
    const auto holder = [&](const CausticCandidate &c) {
      return std::find_if(tiles.begin(), tiles.end(),
                          [&](const CausticTile &t) { return t.used && t.id == c.input->id && t.sub == c.input->sub; });
    };
    for (auto &c : candidates) {
      const float distance = std::hypot(c.center[0] - eye[0], c.center[1] - eye[1], c.center[2] - eye[2]);
      c.score = c.radius > 0 && c.radius <= largest && distance - c.radius <= farthest
                    ? c.weight * c.radius / std::max(distance, c.radius)
                    : 0;
      if (c.score > 0 && holder(c) != tiles.end())
        c.score *= 1.25f;
    }
    std::erase_if(candidates, [](const auto &c) { return !(c.score > 0); });
    const auto before = [](const CausticCandidate &a, const CausticCandidate &b) {
      return a.score != b.score           ? a.score > b.score
             : a.input->id != b.input->id ? a.input->id < b.input->id
                                          : a.input->sub < b.input->sub;
    };
    if (candidates.size() > limit) {
      std::partial_sort(candidates.begin(), candidates.begin() + std::ptrdiff_t(limit), candidates.end(), before);
      candidates.resize(limit);
    }
    std::vector<bool> kept(tiles.size());
    std::vector<const CausticCandidate *> added;
    const auto place = [](CausticTile &t, const CausticCandidate &c) {
      const auto &in = *c.input;
      const float moved = std::hypot(c.center[0] - t.center[0], c.center[1] - t.center[1], c.center[2] - t.center[2]);
      if (!t.used || moved > c.radius)
        t.samples = 0;
      else if (t.model != in.model || t.boundsRevision != in.boundsRevision)
        t.samples = std::min(t.samples, CausticTile::changedHistory);
      t.used = true;
      t.kind = in.caustic;
      t.id = in.id;
      t.sub = in.sub;
      t.boundsRevision = in.boundsRevision;
      t.model = in.model;
      t.first = in.customIndex;
      t.count = in.causticSurfaces;
      t.center = c.center;
      t.radius = c.radius;
      t.round = c.round;
    };
    for (const auto &c : candidates) {
      const auto held = holder(c);
      if (held == tiles.end() || kept[size_t(held - tiles.begin())]) {
        added.push_back(&c);
        continue;
      }
      kept[size_t(held - tiles.begin())] = true;
      place(*held, c);
    }
    for (size_t i = 0; i < tiles.size(); ++i)
      if (!kept[i])
        tiles[i] = {};
    size_t next = 0;
    for (const auto *c : added) {
      while (tiles[next].used)
        ++next;
      place(tiles[next], *c);
    }
  }

  // The tiles traced this frame: those with the least history first, and of
  // the settled ones only the one longest untouched (what they light may move).
  inline std::vector<uint32_t> causticUpdates(std::span<const CausticTile> tiles,
                                              const CausticBudget &budget = {}) {
    std::vector<uint32_t> order;
    for (uint32_t i = 0; i < tiles.size(); ++i)
      if (tiles[i].used)
        order.push_back(i);
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
      const auto &x = tiles[a], &y = tiles[b];
      return x.samples != y.samples ? x.samples < y.samples : x.updated != y.updated ? x.updated < y.updated : a < b;
    });
    size_t count = 0;
    while (count < order.size() && count < budget.updates &&
           (!count || tiles[order[count]].samples < CausticTile::history))
      ++count;
    order.resize(count);
    return order;
  }

  // Rays a side for this frame's tiles (whole groups of 64). One with little
  // history, as while its body moves, has few frames to average: too few rays
  // would show as waves. So it traces a settled tile's whole history in four
  // frames, and fewer as its history grows; tiles changing together share that.
  inline uint32_t causticGrid(std::span<const CausticTile> tiles,
                              const std::vector<uint32_t> &work, const CausticBudget &budget = {}) {
    uint32_t samples = CausticTile::history;
    for (const uint32_t i : work)
      samples = std::min(samples, tiles[i].samples);
    const uint32_t side = samples < 16 ? budget.denseGrid : samples < 32 ? budget.denseGrid / 2 : 0;
    // Tiles of all directions spread their light over more texels.
    const bool around = std::any_of(work.begin(), work.end(), [](uint32_t i) { return i >= CausticTile::limit; });
    return std::max(around ? 2 * budget.grid : budget.grid, uint32_t(float(side) / std::sqrt(float(std::max<size_t>(work.size(), 1)))) / 8 * 8);
  }
} // namespace remix::trace
