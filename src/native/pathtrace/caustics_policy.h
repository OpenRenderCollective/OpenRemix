#pragma once
#include "pathtrace/tlas_policy.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

// The sun's light through and off glass, water and metal (caustics.cpp): where
// the rays start this frame, and how many each body gets.
namespace remix::trace {
  // As the shaders read it (caustics.glsl CausticCaster).
  struct CausticCaster {
    float center[4] = {};
    float area[4] = {};     // corner and size in the window's angles
    uint32_t rays[4] = {};  // first, across, down, colour | 4 reflected | 8 where first met
    uint32_t range[4] = {}; // first surface, surfaces
  };
  static_assert(sizeof(CausticCaster) == 64);
  // The rays start in a window across the light, around what the camera has in
  // front of it: evenly over the angle atan(distance / closeUp), so they are dense
  // close by and go `reach` to each side.
  struct CausticWindow {
    static constexpr float nearMetres = 4, halfMetres = 40, aheadMetres = 4;
    std::array<float, 3> sun{}, u{}, v{};
    float center[2] = {}, closeUp = 1, reach = 1;
    float eye[3] = {}, ahead[3] = {}, metre = 1;
    std::array<std::array<float, 4>, 5> planes{}; // of the view, facing in; zero ones hold everything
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
      closeUp = nearMetres * units;
      reach = halfMetres * units;
      for (int c = 0; c < 3; ++c) {
        const float at = eye[c] + ahead[c] * aheadMetres * units;
        center[0] += at * u[c];
        center[1] += at * v[c];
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
  constexpr size_t causticCasterLimit = 4096;

  // Every body within the window gets its rays: in grids of their own those it
  // bends (one for each colour where they part) and those it reflects, which are
  // few, as that light is faint off glass and water. A body's part goes by the
  // square root of its share of the window, so that a bottle beside a pool still
  // has enough. A wide one is cut into tiles, and most rays go where the light
  // lands in view; some go everywhere, for mirrors. No body is left out for
  // another: more bodies mean fewer rays for each. Returns the rays used.
  inline uint32_t causticCasters(const std::vector<CausticBody> &bodies, const CausticWindow &window, uint32_t budget,
                                 bool parted, bool reflected, std::vector<CausticCaster> &casters) {
    constexpr uint32_t least = 8, most = 1024;
    constexpr float unseen = .08f, tileAngle = .2f;
    casters.clear();
    std::vector<float> weights;
    struct Tile {
      float area[4], bent, mirrored; // how much of each light lands in view
    };
    std::vector<Tile> tiles;
    const float edge = std::atan(window.reach / window.closeUp);
    const auto dot = [](const auto &a, const auto &b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    for (const auto &body : bodies) {
      if (!(body.radius > 0))
        continue;
      const auto &in = *body.input;
      CausticCaster c;
      for (int k = 0; k < 2; ++k) {
        const auto &axis = k ? window.v : window.u;
        const float at = dot(body.center, axis) - window.center[k];
        float reach = 0; // of its box, or of its sphere where that is less
        for (const auto &side : body.half)
          reach += std::abs(dot(side, axis));
        reach = std::min(reach, body.radius) * 1.001f + 1e-4f * window.closeUp;
        const float low = std::max(std::atan((at - reach) / window.closeUp), -edge);
        const float high = std::min(std::atan((at + reach) / window.closeUp), edge);
        c.area[k] = low;
        c.area[2 + k] = high - low;
      }
      if (!(c.area[2] > 0 && c.area[3] > 0))
        continue;
      std::copy(body.center.begin(), body.center.end(), c.center);
      c.center[3] = body.radius;
      c.range[0] = in.customIndex;
      c.range[1] = in.causticSurfaces;
      // Its tiles, those the light meets it in.
      tiles.clear();
      const int across = std::clamp(int(std::ceil(c.area[2] / tileAngle)), 1, 10);
      const int down = std::clamp(int(std::ceil(c.area[3] / tileAngle)), 1, 10);
      for (int y = 0; y < down; ++y)
        for (int x = 0; x < across; ++x) {
          Tile tile;
          tile.area[2] = c.area[2] / float(across);
          tile.area[3] = c.area[3] / float(down);
          tile.area[0] = c.area[0] + float(x) * tile.area[2];
          tile.area[1] = c.area[1] + float(y) * tile.area[3];
          // Its middle and size over the window, and where the sun's ray there passes the body's box.
          const auto place = [&](int k, float part) {
            return window.center[k] + window.closeUp * std::tan(tile.area[k] + part * tile.area[2 + k]);
          };
          const float q[2] = {place(0, .5f), place(1, .5f)};
          const float size = .5f * std::hypot(place(0, 1) - place(0, 0), place(1, 1) - place(1, 0));
          float from = -body.radius, to = body.radius;
          const float along = dot(body.center, window.sun);
          std::array<float, 3> p{};
          for (int k = 0; k < 3; ++k)
            p[size_t(k)] = q[0] * window.u[size_t(k)] + q[1] * window.v[size_t(k)] + along * window.sun[size_t(k)];
          bool meets = true;
          if (across * down > 1)
            for (const auto &side : body.half) {
              const float length = std::hypot(side[0], side[1], side[2]);
              if (!(length > 0))
                continue; // (a flat body: the other two sides' box holds it)
              const float axis[3] = {side[0] / length, side[1] / length, side[2] / length};
              const float offset = dot(p, axis) - dot(body.center, axis), speed = dot(window.sun, axis);
              const float wide = length + size;
              if (std::abs(speed) < 1e-4f) {
                meets &= std::abs(offset) <= wide;
                continue;
              }
              const float a = (-wide - offset) / speed, b = (wide - offset) / speed;
              from = std::max(from, std::min(a, b));
              to = std::min(to, std::max(a, b));
            }
          if (!meets || from > to)
            continue;
          // Bent light goes on about as the sun shines, reflected light anywhere
          // near: how many of nine places in the tile have theirs in view.
          const float middle = .5f * (from + to), depth = .5f * (to - from);
          const float around = size / 3 + std::min(depth, size) + .5f * window.metre;
          int bent = 0, mirrored = 0;
          for (int place9 = 0; place9 < 9; ++place9) {
            const float across9 = place(0, (float(place9 % 3) + .5f) / 3) - q[0];
            const float down9 = place(1, (float(place9 / 3) + .5f) / 3) - q[1];
            const auto after = [&](float metres) {
              std::array<float, 3> at = p;
              for (size_t k = 0; k < 3; ++k)
                at[k] += across9 * window.u[k] + down9 * window.v[k] + (middle + metres * window.metre) * window.sun[k];
              return at;
            };
            bool seen = false;
            for (int step = 0; step <= 6 && !seen; ++step)
              seen = window.sees(after(1.5f * float(step)), around + .25f * float(step) * window.metre);
            bent += seen;
            mirrored += window.sees(after(0), around + 5 * window.metre);
          }
          tile.bent = std::max(unseen, float(bent) / 9);
          tile.mirrored = std::max(unseen, float(mirrored) / 9);
          tiles.push_back(tile);
        }
      const auto add = [&](uint32_t kind, float share, float Tile::*view) {
        float covered = 0;
        for (const auto &tile : tiles)
          covered += tile.area[2] * tile.area[3] * tile.*view;
        for (const auto &tile : tiles) {
          std::copy(tile.area, tile.area + 4, c.area);
          c.rays[3] = kind;
          casters.push_back(c);
          weights.push_back(share * std::sqrt(covered) * tile.area[2] * tile.area[3] * tile.*view / covered);
        }
      };
      if (in.causticKinds & InstanceInput::causticBends) {
        if (parted)
          for (uint32_t colour = 0; colour < 3; ++colour)
            add(colour, .45f, &Tile::bent);
        else
          add(3, 1, &Tile::bent);
      }
      if (reflected && (in.causticKinds & InstanceInput::causticReflects))
        add(3 | 4 | (in.causticKinds & InstanceInput::causticOnce ? 8 : 0),
            in.causticKinds & InstanceInput::causticBends ? .2f : 1.f, &Tile::mirrored);
    }
    if (casters.size() > causticCasterLimit) {
      // (The smallest of more bodies than that are far or tiny.)
      std::vector<size_t> order(casters.size());
      for (size_t i = 0; i < order.size(); ++i)
        order[i] = i;
      std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return weights[a] > weights[b]; });
      std::vector<CausticCaster> kept;
      std::vector<float> keptWeights;
      for (size_t i = 0; i < causticCasterLimit; ++i)
        kept.push_back(casters[order[i]]), keptWeights.push_back(weights[order[i]]);
      casters = std::move(kept);
      weights = std::move(keptWeights);
    }
    float total = 0;
    for (const float w : weights)
      total += w;
    uint32_t first = 0;
    const float free = float(budget) - float(casters.size()) * least * least * 2;
    for (size_t i = 0; i < casters.size(); ++i) {
      auto &c = casters[i];
      const float count = std::max(free * weights[i] / total, float(least * least));
      const float shape = std::sqrt(std::clamp(c.area[2] / c.area[3], 1.f / 16, 16.f));
      const float side = std::sqrt(count);
      // No closer than a millimetre and a half in the middle of the window: finer is no longer seen.
      const auto across = [&](float part, float size) {
        const float finest = size * CausticWindow::nearMetres / .0015f;
        return uint32_t(std::clamp(std::min(part, finest), float(least), float(most)));
      };
      c.rays[0] = first;
      c.rays[1] = across(side * shape, c.area[2]);
      c.rays[2] = across(side / shape, c.area[3]);
      first += c.rays[1] * c.rays[2];
    }
    return first;
  }
} // namespace remix::trace
