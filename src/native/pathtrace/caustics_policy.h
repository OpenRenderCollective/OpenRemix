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
    float eye[3] = {}, ahead[3] = {};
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
      closeUp = nearMetres * units;
      reach = halfMetres * units;
      for (int c = 0; c < 3; ++c) {
        const float at = eye[c] + ahead[c] * aheadMetres * units;
        center[0] += at * u[c];
        center[1] += at * v[c];
      }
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
    return quality == 0 ? 1u << 17 : quality == 1 ? 3u << 17 : 1u << 20;
  }
  constexpr size_t causticCasterLimit = 2048;

  // Every body within the window gets its rays: in grids of their own those it
  // bends (one for each colour where they part) and those it reflects. A
  // body's part goes by the square root of its share of the window, so that a
  // bottle beside a pool still has enough. No body is left out for another:
  // more bodies mean fewer rays for each. Returns the rays used.
  inline uint32_t causticCasters(const std::vector<CausticBody> &bodies, const CausticWindow &window, uint32_t budget,
                                 bool parted, bool reflected, std::vector<CausticCaster> &casters) {
    constexpr uint32_t least = 8, most = 1024;
    casters.clear();
    std::vector<float> weights;
    const float edge = std::atan(window.reach / window.closeUp);
    for (const auto &body : bodies) {
      if (!(body.radius > 0))
        continue;
      const auto &in = *body.input;
      CausticCaster c;
      float ahead = 0;
      for (int k = 0; k < 3; ++k)
        ahead += (body.center[k] - window.eye[k]) * window.ahead[k];
      for (int k = 0; k < 2; ++k) {
        const auto &axis = k ? window.v : window.u;
        const float at =
            body.center[0] * axis[0] + body.center[1] * axis[1] + body.center[2] * axis[2] - window.center[k];
        float reach = 0; // of its box, or of its sphere where that is less
        for (const auto &side : body.half)
          reach += std::abs(side[0] * axis[0] + side[1] * axis[1] + side[2] * axis[2]);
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
      // Behind the camera its light may still land in view, but seldom does.
      const float weight = std::sqrt(c.area[2] * c.area[3]) * (ahead < -body.radius - window.closeUp ? .3f : 1.f);
      const auto add = [&](uint32_t kind, float share) {
        c.rays[3] = kind;
        casters.push_back(c);
        weights.push_back(weight * share);
      };
      if (in.causticKinds & InstanceInput::causticBends) {
        if (parted)
          for (uint32_t colour = 0; colour < 3; ++colour)
            add(colour, .5f);
        else
          add(3, 1);
      }
      if (reflected && (in.causticKinds & InstanceInput::causticReflects))
        add(3 | 4 | (in.causticKinds & InstanceInput::causticOnce ? 8 : 0),
            in.causticKinds & InstanceInput::causticBends ? .5f : 1.f);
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
