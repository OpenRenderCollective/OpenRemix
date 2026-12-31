#pragma once
#include "pathtrace/tlas_policy.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <unordered_map>
#include <vector>

// The sun's light through and off glass, water and metal (caustics.cpp): where
// the rays start this frame, and how many each body gets.
namespace remix::trace {
  // As the shaders read it (caustics.glsl CausticCaster).
  struct CausticCaster {
    float center[4] = {};
    float area[4] = {};     // corner and size over the window, from its centre
    uint32_t rays[4] = {};  // first, across, down, colour | 4 reflected | 8 where first met
    uint32_t range[4] = {}; // first surface, surfaces, the tile's own number
  };
  static_assert(sizeof(CausticCaster) == 64);
  // The rays start in a window across the light around what the camera has in
  // front of it, `reach` to each side.
  struct CausticWindow {
    static constexpr float halfMetres = 40, aheadMetres = 3;
    std::array<float, 3> sun{}, u{}, v{};
    double center[2] = {};
    float reach = 1, metre = 1;
    float eye[3] = {}, ahead[3] = {}, focus[3] = {}; // focus: the rays are the denser the nearer to it
    std::array<std::array<float, 4>, 5> planes{};    // of the view, facing in; zero ones hold everything
    // units: world units a metre.
    CausticWindow(const float direction[3], const float from[3], const float forward[3], float units) {
      const float length = std::hypot(direction[0], direction[1], direction[2]);
      for (int c = 0; c < 3; ++c)
        sun[c] = direction[c] / length, eye[c] = from[c], ahead[c] = forward[c];
      const std::array<float, 3> axis =
          std::abs(sun[2]) < .999f ? std::array<float, 3>{0, 0, 1} : std::array<float, 3>{0, 1, 0};
      const auto cross = [](const std::array<float, 3> &a, const std::array<float, 3> &b) {
        return std::array<float, 3>{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
      };
      u = cross(axis, sun);
      const float scale = 1 / std::hypot(u[0], u[1], u[2]);
      for (float &x : u)
        x *= scale;
      v = cross(sun, u);
      metre = units;
      reach = halfMetres * units;
      for (int c = 0; c < 3; ++c) {
        focus[c] = eye[c] + ahead[c] * aheadMetres * units;
        center[0] += double(focus[c]) * u[c];
        center[1] += double(focus[c]) * v[c];
      }
    }
    // The planes of a view: clip space from the world, column by column.
    void view(const float *m) {
      const auto row = [&](int r) { return std::array<float, 4>{m[r], m[4 + r], m[8 + r], m[12 + r]}; };
      const auto w = row(3);
      for (int i = 0; i < 5; ++i) {
        const auto side = i < 4 ? row(i / 2) : std::array<float, 4>{};
        auto &plane = planes[size_t(i)];
        for (size_t k = 0; k < 4; ++k)
          plane[k] = w[k] + (i & 1 ? -side[k] : side[k]);
        const float length = std::hypot(plane[0], plane[1], plane[2]);
        for (float &k : plane)
          k = length > 0 ? k / length : 0;
      }
    }
    bool sees(const std::array<float, 3> &p, float radius) const {
      for (const auto &plane : planes)
        if (plane[0] * p[0] + plane[1] * p[1] + plane[2] * p[2] + plane[3] < -radius)
          return false;
      return true;
    }
  };
  struct CausticBody {
    const InstanceInput *input = nullptr;
    std::array<float, 3> center{};
    float half[3][3] = {}; // its box, from the centre to the middle of each side
    float radius = 0;      // of its bounding sphere
  };
  // The body's bounding sphere in the world; a zero radius if it has none.
  inline CausticBody causticBounds(const InstanceInput &input) {
    CausticBody body{&input};
    const auto &m = input.model;
    const auto &b = input.causticBounds;
    float scale = 0;
    for (int k = 0; k < 3; ++k) {
      body.center[k] =
          m[k] * .5f * (b[0] + b[3]) + m[4 + k] * .5f * (b[1] + b[4]) + m[8 + k] * .5f * (b[2] + b[5]) + m[12 + k];
      scale = std::max(scale, std::hypot(m[k * 4], m[k * 4 + 1], m[k * 4 + 2]));
      for (int side = 0; side < 3; ++side)
        body.half[side][k] = m[side * 4 + k] * .5f * (b[side + 3] - b[side]);
    }
    body.radius = input.causticRadius * scale;
    if (!std::isfinite(body.radius + body.center[0] + body.center[1] + body.center[2]))
      body.radius = 0;
    return body;
  }
  // Rays a frame by quality (rtx.native.pathtrace.causticsQuality).
  constexpr uint32_t causticRays(uint32_t quality) {
    return quality == 0 ? 1u << 17 : quality == 1 ? 1u << 18 : 3u << 18;
  }
  constexpr size_t causticCasterLimit = 8192;

  // The rays a side each body's tiles had, kept while about as many are due.
  using CausticSides = std::unordered_map<uint64_t, uint32_t>;

  // Every body within the window gets its rays: in grids of their own those it
  // bends (one for each colour where they part) and those it reflects, which are
  // few, as that light is faint off glass and water. A body's part goes by the
  // square root of the view it takes up, so that a bottle beside a pool still
  // has enough. No body is left out for another: more bodies mean fewer rays for
  // each. Returns the rays used.
  //
  // The rays belong to the world, not to the camera, or all of them would land
  // elsewhere whenever it moves, and their grain shimmer: they start in tiles
  // of a power of two a side, at whole multiples of it across the light, the
  // smaller the nearer the camera. Tiles whose light lands out of view have a
  // sixteenth of the rays (for mirrors).
  inline uint32_t causticCasters(const std::vector<CausticBody> &bodies, const CausticWindow &window, uint32_t budget,
                                 bool parted, bool reflected, std::vector<CausticCaster> &casters,
                                 CausticSides &sides) {
    casters.clear();
    const auto dot = [](const auto &a, const auto &b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    struct Tile {
      int x, y;
      float size;
      bool bent, mirrored; // whether each light lands in view
      float view;          // how large it looks
    };
    struct Grid {
      size_t first, tiles; // of `placed`
      uint32_t kind;
      float weight;
      bool mirrored;
      const CausticBody *body;
    };
    std::vector<Tile> placed;
    std::vector<Grid> grids;
    for (const auto &body : bodies) {
      if (!(body.radius > 0))
        continue;
      double low[2], high[2];
      float extent = 0;
      bool within = true;
      for (int k = 0; k < 2; ++k) {
        const auto &axis = k ? window.v : window.u;
        double at = 0;
        for (size_t c = 0; c < 3; ++c)
          at += double(body.center[c]) * axis[c];
        float half = 0; // of its box, or of its sphere where that is less
        for (const auto &side : body.half)
          half += std::abs(dot(side, axis));
        half = std::min(half, body.radius) * 1.001f + 1e-4f * window.metre;
        low[k] = std::max(at - half, window.center[k] - window.reach);
        high[k] = std::min(at + half, window.center[k] + window.reach);
        within &= low[k] < high[k];
        extent = std::max(extent, 2 * half);
      }
      if (!within)
        continue;
      const size_t first = placed.size();
      const float along = dot(body.center, window.sun);
      const auto visit = [&](const auto &self, int x, int y, float size) -> void {
        const double corner[2] = {double(x) * size, double(y) * size};
        for (int k = 0; k < 2; ++k)
          if (corner[k] >= high[k] || corner[k] + size <= low[k])
            return;
        // Where the sun's ray through its middle passes the body's box.
        const double q[2] = {corner[0] + .5 * size, corner[1] + .5 * size};
        std::array<float, 3> p{};
        for (size_t k = 0; k < 3; ++k)
          p[k] = float(q[0] * window.u[k] + q[1] * window.v[k] + double(along) * window.sun[k]);
        float from = -body.radius, to = body.radius;
        for (const auto &side : body.half) {
          const float length = std::hypot(side[0], side[1], side[2]);
          if (!(length > 0))
            continue; // (a flat body: the other two sides' box holds it)
          const float axis[3] = {side[0] / length, side[1] / length, side[2] / length};
          const float offset = dot(p, axis) - dot(body.center, axis), speed = dot(window.sun, axis);
          const float wide = length + .71f * size;
          if (std::abs(speed) < 1e-4f) {
            if (std::abs(offset) > wide)
              return;
            continue;
          }
          const float a = (-wide - offset) / speed, b = (wide - offset) / speed;
          from = std::max(from, std::min(a, b));
          to = std::min(to, std::max(a, b));
        }
        if (from > to)
          return;
        const auto after = [&](float metres) {
          std::array<float, 3> at = p;
          for (size_t k = 0; k < 3; ++k)
            at[k] += (.5f * (from + to) + metres * window.metre) * window.sun[k];
          return at;
        };
        const auto middle = after(0);
        const float distance =
            std::hypot(middle[0] - window.focus[0], middle[1] - window.focus[1], middle[2] - window.focus[2]);
        const float nearest = std::max(distance - .71f * size, window.metre);
        if (size > .5f * nearest || size > .7f * extent) {
          for (int k = 0; k < 4; ++k)
            self(self, 2 * x + (k & 1), 2 * y + (k >> 1), .5f * size);
          return;
        }
        // Bent light goes on about as the sun shines, reflected light anywhere near.
        const float around = .71f * size + std::min(.5f * (to - from), size) + window.metre;
        Tile tile{x, y, size, false, window.sees(middle, around + 5 * window.metre), 0};
        // (Not quite: water turns it by up to a third of the way it goes, glass's edges anywhere near.)
        for (int step = 0; step <= 8 && !tile.bent; ++step)
          tile.bent = window.sees(after(1.5f * float(step)), around + .6f * float(step) * window.metre);
        tile.view = size * size / (distance * distance + window.metre * window.metre);
        placed.push_back(tile);
      };
      const float root = std::exp2(std::ceil(std::log2(extent)));
      for (int y = int(std::floor(low[1] / root)); y <= int(std::floor(high[1] / root)); ++y)
        for (int x = int(std::floor(low[0] / root)); x <= int(std::floor(high[0] / root)); ++x)
          visit(visit, x, y, root);
      if (placed.size() == first)
        continue;
      const uint8_t kinds = body.input->causticKinds;
      const auto add = [&](uint32_t kind, float share, bool mirrored) {
        float view = 0;
        for (size_t i = first; i < placed.size(); ++i)
          view += placed[i].view * ((mirrored ? placed[i].mirrored : placed[i].bent) ? 1.f : 1.f / 16);
        grids.push_back({first, placed.size() - first, kind, share * std::sqrt(view), mirrored, &body});
      };
      if (kinds & InstanceInput::causticBends) {
        if (parted)
          for (uint32_t colour = 0; colour < 3; ++colour)
            add(colour, .45f, false);
        else
          add(3, 1, false);
      }
      if (reflected && (kinds & InstanceInput::causticReflects))
        add(3 | 4 | (kinds & InstanceInput::causticOnce ? 8 : 0), kinds & InstanceInput::causticBends ? .3f : 1.f,
            true);
    }
    float total = 0;
    size_t count = 0;
    for (const auto &grid : grids)
      total += grid.weight, count += grid.tiles;
    // (More tiles than there is room for: the grids of the smallest weight go without.)
    if (count > causticCasterLimit)
      std::stable_sort(grids.begin(), grids.end(), [](const Grid &a, const Grid &b) { return a.weight > b.weight; });
    CausticSides used;
    uint32_t first = 0;
    for (const auto &grid : grids) {
      if (casters.size() + grid.tiles > causticCasterLimit)
        continue;
      float full = 0;
      for (size_t i = grid.first; i < grid.first + grid.tiles; ++i)
        full += (grid.mirrored ? placed[i].mirrored : placed[i].bent) ? 1.f : 1.f / 16;
      const auto &in = *grid.body->input;
      const uint64_t key = (in.id * 0x9e3779b97f4a7c15ull ^ in.sub) * 16 + (grid.kind & 15);
      const float due = std::sqrt(.8f * float(budget) * grid.weight / total / full);
      auto held = sides.find(key);
      uint32_t side = held == sides.end() ? 0 : held->second;
      if (std::abs(due - float(side)) > .15f * float(side))
        side = uint32_t(std::clamp(due, 4.f, 512.f)) / 4 * 4;
      used[key] = side;
      for (size_t i = grid.first; i < grid.first + grid.tiles; ++i) {
        const auto &tile = placed[i];
        CausticCaster c;
        std::copy(grid.body->center.begin(), grid.body->center.end(), c.center);
        c.center[3] = grid.body->radius;
        c.area[0] = float(double(tile.x) * tile.size - window.center[0]);
        c.area[1] = float(double(tile.y) * tile.size - window.center[1]);
        c.area[2] = c.area[3] = tile.size;
        // No closer than a millimetre and a half: finer is no longer seen.
        const uint32_t finest = std::max(4u, uint32_t(tile.size / (.0015f * window.metre)) / 4 * 4);
        const bool seen = grid.mirrored ? tile.mirrored : tile.bent;
        const uint32_t rays = std::min(seen ? side : std::max(side / 16 * 4, 4u), finest);
        c.rays[0] = first;
        c.rays[1] = c.rays[2] = rays;
        c.rays[3] = grid.kind;
        c.range[0] = in.customIndex;
        c.range[1] = in.causticSurfaces;
        c.range[2] = uint32_t(tile.x) * 0x9e3779b1u ^ uint32_t(tile.y) * 0x85ebca77u ^ uint32_t(key);
        first += rays * rays;
        casters.push_back(c);
      }
    }
    sides = std::move(used);
    return first;
  }
} // namespace remix::trace
