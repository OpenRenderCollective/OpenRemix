#pragma once
#include "pathtrace/tlas_policy.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

// The sun's light through and off glass, water and metal (caustics.cpp): where
// the rays start this frame, and how many each body gets.
namespace remix::trace {
  // As the shaders read it (caustics.glsl CausticCaster).
  struct CausticCaster {
    float center[4] = {};
    float area[4] = {};     // corner and size over the window, from its centre
    uint32_t rays[4] = {};  // first, a side, their level (its float's bits), kind (causticMirrored...)
    uint32_t range[4] = {}; // first surface, surfaces, the tile's own number, detail (its float's bits)
  };
  static_assert(sizeof(CausticCaster) == 64);
  // What a grid's rays do: the colour they stand for (3: all), and
  constexpr uint32_t causticMirrored = 4, // their light counts once reflected,
      causticFirst = 8,                   // where they first meet the body,
      causticLater = 16;                  // or anywhere after that.
  // The rays start in a window across the light around the camera, `reach` to each side.
  struct CausticWindow {
    static constexpr float halfMetres = 40;
    std::array<float, 3> sun{}, u{}, v{};
    double center[2] = {};
    float reach = 1, metre = 1;
    float eye[3] = {};
    std::array<std::array<float, 4>, 5> planes{}; // of the view, facing in; zero ones hold everything
    // units: world units a metre.
    CausticWindow(const float direction[3], const float from[3], float units) {
      const float length = std::hypot(direction[0], direction[1], direction[2]);
      for (int c = 0; c < 3; ++c)
        sun[c] = direction[c] / length, eye[c] = from[c];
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
        center[0] += double(eye[c]) * u[c];
        center[1] += double(eye[c]) * v[c];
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
    return quality == 0 ? 1u << 17 : quality == 1 ? 1u << 18 : 1u << 19;
  }
  constexpr size_t causticCasterLimit = 8192;
  // Within so many metres of the eye the rays are as dense everywhere: light
  // through water lands well past where it entered, and is seen there.
  constexpr float causticNear = 5;

  // How fine each grid's rays are (causticSpacing), kept from frame to frame and
  // led slowly to what is due.
  using CausticDetails = std::unordered_map<uint64_t, float>;

  // How far the light that passes p lands out of view, 0 to 1 (caustics.glsl
  // causticHidden): the least on its way of up to 32 m, by halves, as how far
  // it is outside the planes only falls, then rises.
  inline float causticHidden(const CausticWindow &window, const std::array<float, 3> &p, bool mirrored) {
    float least = 1e30f, at = mirrored ? 0.f : 16.f;
    for (float step = 8; step > .1f; step *= .5f) {
      float out = -1e30f, slope = 0;
      for (const auto &plane : window.planes) {
        float in = plane[3], turn = 0;
        for (size_t k = 0; k < 3; ++k)
          in += plane[k] * (p[k] + at * window.metre * window.sun[k]), turn += plane[k] * window.sun[k];
        if (-in > out)
          out = -in, slope = -turn;
      }
      const float spread = mirrored ? 7.f : 1.5f + .3f * at; // how far aside it may be bent
      least = std::min(least, out - spread * window.metre);
      if (mirrored)
        break;
      at += slope > .3f ? -step : step;
    }
    return least / (3 * window.metre);
  }

  // Every body within the window gets its rays: in grids of their own those it
  // bends (one for each colour where they part) and those it reflects, where
  // they first meet it and after, which are fewer, as that light is faint off
  // glass and water. A body's part goes by the square root of the view it takes
  // up, so that a bottle beside a pool still has enough. No body is left out for
  // another: more bodies mean fewer rays for each. Returns the rays used.
  //
  // The rays belong to the world, not to the camera, or their pattern would
  // shimmer whenever it moves: they start at whole multiples of a power of two
  // across the light. The spacing due at a place is detail times its distance
  // from the eye, and more where the light lands out of view. The two powers of
  // two around it are both traced, each weighted by how near it is to what is
  // due (causticTrace): nothing jumps from one to the next.
  inline uint32_t causticCasters(const std::vector<CausticBody> &bodies, const CausticWindow &window, uint32_t budget,
                                 bool parted, bool reflected, std::vector<CausticCaster> &casters,
                                 CausticDetails &details) {
    casters.clear();
    const auto dot = [](const auto &a, const auto &b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    struct Grid {
      const CausticBody *body;
      uint32_t kind;
      float weight;
      double low[2], high[2];
    };
    std::vector<Grid> grids;
    float total = 0;
    for (const auto &body : bodies) {
      if (!(body.radius > 0))
        continue;
      Grid grid{&body, 0, 0, {}, {}};
      bool within = true;
      float across = 1;
      for (int k = 0; k < 2; ++k) {
        const auto &axis = k ? window.v : window.u;
        double at = 0;
        for (size_t c = 0; c < 3; ++c)
          at += double(body.center[c]) * axis[c];
        float half = 0; // of its box, or of its sphere where that is less
        for (const auto &side : body.half)
          half += std::abs(dot(side, axis));
        half = std::min(half, body.radius) * 1.001f + 1e-4f * window.metre;
        grid.low[k] = std::max(at - half, window.center[k] - window.reach);
        grid.high[k] = std::min(at + half, window.center[k] + window.reach);
        within &= grid.low[k] < grid.high[k];
        across *= half;
      }
      if (!within)
        continue;
      // How large it looks: a wide one at most as what is close by of it.
      const float distance = std::max(std::hypot(body.center[0] - window.eye[0], body.center[1] - window.eye[1],
                                                 body.center[2] - window.eye[2]) -
                                          body.radius,
                                      0.f) +
                             window.metre;
      const float view = std::sqrt(std::min(across / (distance * distance), 9.f));
      const uint8_t kinds = body.input->causticKinds;
      const auto add = [&](uint32_t kind, float share) {
        grid.kind = kind;
        // (Less for one all of whose light is out of view: smoothly, as it turns.)
        const float out = std::clamp(causticHidden(window, body.center, (kind & causticMirrored) != 0) -
                                         body.radius / (3 * window.metre),
                                     0.f, 1.f);
        grid.weight = view * share * (1 - .7f * out);
        total += grid.weight;
        grids.push_back(grid);
      };
      const bool bends = kinds & InstanceInput::causticBends;
      if (bends) {
        for (uint32_t colour = parted ? 0 : 3; colour < (parted ? 3u : 4u); ++colour)
          add(colour, parted ? .45f : 1.f);
      }
      if (reflected && (kinds & InstanceInput::causticReflects)) {
        add(3 | causticMirrored | causticFirst, bends ? .3f : 1.f);
        if (!(kinds & InstanceInput::causticOnce) || bends)
          for (uint32_t colour = parted && bends ? 0 : 3; colour < (parted && bends ? 3u : 4u); ++colour)
            add(colour | causticMirrored | causticLater, parted && bends ? .12f : .25f);
      }
    }
    // The tiles of a grid at that detail, appended; returns their rays.
    const auto place = [&](const Grid &grid, uint64_t key, float detail, bool keep) {
      const auto &body = *grid.body;
      const bool mirrored = (grid.kind & causticMirrored) != 0;
      const float finest = std::log2(.0015f * window.metre), along = dot(body.center, window.sun);
      double eye[2] = {};
      for (size_t c = 0; c < 3; ++c)
        eye[0] += double(window.eye[c]) * window.u[c], eye[1] += double(window.eye[c]) * window.v[c];
      // The least and the most spacing due around p, as powers of two.
      const auto due = [&](const std::array<float, 3> &p, float radius) {
        const float distance = std::hypot(p[0] - window.eye[0], p[1] - window.eye[1], p[2] - window.eye[2]);
        const float hidden = causticHidden(window, p, mirrored), slack = radius / (3 * window.metre);
        const auto level = [&](float d, float h) {
          return std::max(
              std::log2(detail * std::hypot(d, causticNear * window.metre)) + 2.5f * std::clamp(h, 0.f, 1.f), finest);
        };
        return std::array<float, 2>{level(std::max(distance - radius, 0.f), hidden - slack),
                                    level(distance + radius, hidden + slack)};
      };
      const auto all = due(body.center, body.radius);
      uint32_t rays = 0;
      for (int level = int(std::floor(all[0])); level <= int(std::ceil(all[1])); ++level) {
        const double spacing = std::exp2(double(level));
        // Not past where twice this spacing is due, however well it is seen.
        const double beyond = 2 * spacing / detail;
        double low[2], high[2], size = 0;
        bool some = true;
        for (int k = 0; k < 2; ++k) {
          low[k] = std::max(grid.low[k], eye[k] - beyond);
          high[k] = std::min(grid.high[k], eye[k] + beyond);
          some &= low[k] < high[k];
          size = std::max(size, grid.high[k] - grid.low[k]);
        }
        if (!some)
          continue;
        const uint32_t side = uint32_t(std::clamp(std::exp2(std::ceil(std::log2(size / spacing))), 8., 16.));
        const double tile = spacing * side;
        for (int64_t y = int64_t(std::floor(low[1] / tile)); double(y) * tile < high[1]; ++y)
          for (int64_t x = int64_t(std::floor(low[0] / tile)); double(x) * tile < high[0]; ++x) {
            // Where the sun's ray through its middle passes the body's box.
            const double q[2] = {(double(x) + .5) * tile, (double(y) + .5) * tile};
            std::array<float, 3> p{};
            for (size_t k = 0; k < 3; ++k)
              p[k] = float(q[0] * window.u[k] + q[1] * window.v[k] + double(along) * window.sun[k]);
            float from = -body.radius, to = body.radius;
            bool meets = true;
            for (int k = 0; k < 3; ++k) {
              const auto &half = body.half[k], &a = body.half[(k + 1) % 3], &b = body.half[(k + 2) % 3];
              const float length = std::hypot(half[0], half[1], half[2]);
              float axis[3] = {half[0], half[1], half[2]};
              if (!(length > 1e-4f * body.radius)) // (a flat body: across its other sides)
                for (int i = 0; i < 3; ++i)
                  axis[i] = a[(i + 1) % 3] * b[(i + 2) % 3] - a[(i + 2) % 3] * b[(i + 1) % 3];
              const float scale = std::hypot(axis[0], axis[1], axis[2]);
              if (!(scale > 0))
                continue;
              for (float &x : axis)
                x /= scale;
              const float offset = dot(p, axis) - dot(body.center, axis), speed = dot(window.sun, axis);
              const float wide = length + .71f * float(tile);
              if (std::abs(speed) < 1e-4f) {
                meets &= std::abs(offset) <= wide;
                continue;
              }
              const float enter = (-wide - offset) / speed, leave = (wide - offset) / speed;
              from = std::max(from, std::min(enter, leave));
              to = std::min(to, std::max(enter, leave));
            }
            if (!meets || from > to)
              continue;
            for (size_t k = 0; k < 3; ++k)
              p[k] += .5f * (from + to) * window.sun[k];
            // (By its distance alone first: what is out of view only adds to it, 2.5 at most.)
            const float slack = .71f * float(tile) + .5f * (to - from);
            const float away = std::hypot(p[0] - window.eye[0], p[1] - window.eye[1], p[2] - window.eye[2]);
            const float least = detail * std::hypot(std::max(away - slack, 0.f), causticNear * window.metre),
                        most = detail * std::hypot(away + slack, causticNear * window.metre);
            if (least >= 2 * spacing || std::max(most * 5.66f, .0015f * window.metre) <= .5 * spacing)
              continue;
            const auto here = due(p, slack);
            if (here[1] <= float(level - 1) || here[0] >= float(level + 1))
              continue;
            rays += side * side;
            if (!keep || casters.size() >= causticCasterLimit)
              continue;
            CausticCaster c;
            std::copy(body.center.begin(), body.center.end(), c.center);
            c.center[3] = body.radius;
            c.area[0] = float(double(x) * tile - window.center[0]);
            c.area[1] = float(double(y) * tile - window.center[1]);
            c.area[2] = c.area[3] = float(tile);
            c.rays[1] = side;
            const float power = float(level);
            std::memcpy(&c.rays[2], &power, 4);
            c.rays[3] = grid.kind;
            c.range[0] = body.input->customIndex;
            c.range[1] = body.input->causticSurfaces;
            c.range[2] = uint32_t(x) * 0x9e3779b1u ^ uint32_t(y) * 0x85ebca77u ^ uint32_t(level) * 0xc2b2ae3du ^
                         uint32_t(key >> 8);
            std::memcpy(&c.range[3], &detail, 4);
            casters.push_back(c);
          }
      }
      return rays;
    };
    CausticDetails used;
    uint64_t last = 0;
    size_t start = 0; // the last grid's first tile
    for (const auto &grid : grids) {
      const auto &in = *grid.body->input;
      // (The colours of a kind share theirs, and so their places.)
      const uint64_t key = (in.id * 0x9e3779b97f4a7c15ull ^ in.sub) << 5 | (grid.kind & 28);
      if (&grid != grids.data() && key == last) {
        const size_t end = casters.size();
        for (size_t i = start; i < end && casters.size() < causticCasterLimit; ++i) {
          casters.push_back(casters[i]);
          casters.back().rays[3] = grid.kind;
        }
        start = end;
        continue;
      }
      last = key;
      start = casters.size();
      const float due = std::max(.75f * float(budget) * grid.weight / total, 64.f);
      const auto held = details.find(key);
      float detail;
      if (held == details.end()) {
        detail = .01f;
        for (int i = 0; i < 12; ++i) {
          const float rays = float(std::max(place(grid, key, detail, false), 1u));
          if (rays < 1.2f * due && (rays > .8f * due || detail <= 2e-4f))
            break;
          detail = std::clamp(detail * std::clamp(std::sqrt(rays / due), .3f, 3.f), 2e-4f, 4.f);
        }
      } else
        detail = held->second;
      const float rays = float(std::max(place(grid, key, detail, true), 1u));
      // Toward what is due by a hundredth or two a frame, unless far too many.
      const float ratio = std::sqrt(rays / due);
      const float step = std::abs(ratio - 1) < .06f ? 1 : ratio > 1.5f ? ratio : std::clamp(ratio, .985f, 1.02f);
      const auto [entry, fresh] = used.try_emplace(key, std::clamp(detail * step, 2e-4f, 4.f));
      (void)entry, (void)fresh;
    }
    details = std::move(used);
    uint32_t first = 0;
    for (auto &c : casters) {
      c.rays[0] = first;
      first += c.rays[1] * c.rays[1];
    }
    // (More than there is room for, as when the camera has jumped: the last wait for the next frame.)
    while (first > budget * 2) {
      first -= casters.back().rays[1] * casters.back().rays[1];
      casters.pop_back();
    }
    return first;
  }
} // namespace remix::trace
