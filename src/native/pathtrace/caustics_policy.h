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
  // How far a body's rays go by the camera: a wide one's (water) wholly, as it
  // has too few to be dense throughout. One up to 8 m in radius has the same rays
  // wherever the camera is and looks: its light would change with them.
  inline float causticWide(float metres) { return std::clamp((metres - 8) / 5, 0.f, 1.f); }

  // How fine each grid's rays are (causticSpacing), kept from frame to frame and
  // led slowly to what is due.
  struct CausticDetail {
    float detail = 0;
    float level = 0; // the one spacing (log2) a body of moderate size has, or is led to
    bool operator==(const CausticDetail &) const = default;
  };
  using CausticDetails = std::unordered_map<uint64_t, CausticDetail>;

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
      // (By its size, not by how large it looks, which changes at every step.)
      const float distance = std::max(std::hypot(body.center[0] - window.eye[0], body.center[1] - window.eye[1],
                                                 body.center[2] - window.eye[2]) -
                                          body.radius,
                                      0.f) +
                             window.metre;
      const float away = distance / (15 * window.metre), wide = causticWide(body.radius / window.metre);
      const float view = std::pow(std::min(across / (window.metre * window.metre), 25.f), .25f) / (1 + away * away);
      const uint8_t kinds = body.input->causticKinds;
      const auto add = [&](uint32_t kind, float share) {
        grid.kind = kind;
        // (Less for one all of whose light is out of view: smoothly, as it turns.)
        const float out = std::clamp(causticHidden(window, body.center, (kind & causticMirrored) != 0) -
                                         body.radius / (3 * window.metre),
                                     0.f, 1.f);
        grid.weight = view * share * (1 - .95f * out * wide);
        total += grid.weight;
        grids.push_back(grid);
      };
      const bool bends = kinds & InstanceInput::causticBends;
      // (Water needs every ray for its ripples, finer than glass is cut: its
      // colours, which hardly part, go together. What it reflects is mostly sky's.)
      const bool apart = parted && bends && wide <= 0;
      if (bends) {
        for (uint32_t colour = apart ? 0 : 3; colour < (apart ? 3u : 4u); ++colour)
          add(colour, apart ? .45f : 1.f);
      }
      if (reflected && (kinds & InstanceInput::causticReflects)) {
        add(3 | causticMirrored | causticFirst, bends ? .3f - .2f * wide : 1.f);
        if (!(kinds & InstanceInput::causticOnce) || bends)
          for (uint32_t colour = apart ? 0 : 3; colour < (apart ? 3u : 4u); ++colour)
            add(colour | causticMirrored | causticLater, apart ? .12f : .25f - .2f * wide);
      }
    }
    // The tiles of a grid at that detail, appended; returns how many rays count.
    const auto place = [&](const Grid &grid, uint64_t key, float detail, bool keep) {
      const auto &body = *grid.body;
      const bool mirrored = (grid.kind & causticMirrored) != 0;
      const float finest = std::log2(.0015f * window.metre), along = dot(body.center, window.sun);
      double eye[2] = {};
      for (size_t c = 0; c < 3; ++c)
        eye[0] += double(window.eye[c]) * window.u[c], eye[1] += double(window.eye[c]) * window.v[c];
      // The least and the most spacing due around p, as powers of two.
      const float wide = causticWide(body.radius / window.metre);
      const auto reach = [&](float d) { // as causticSpacing
        return 10 * window.metre + wide * (std::hypot(d, causticNear * window.metre) - 10 * window.metre);
      };
      const auto due = [&](const std::array<float, 3> &p, float radius) {
        const float distance = std::hypot(p[0] - window.eye[0], p[1] - window.eye[1], p[2] - window.eye[2]);
        const float hidden = causticHidden(window, p, mirrored), slack = radius / (3 * window.metre);
        const auto level = [&](float d, float h) {
          return std::max(std::log2(detail * reach(d)) + 2.5f * wide * std::clamp(h, 0.f, 1.f), finest);
        };
        return std::array<float, 2>{level(std::max(distance - radius, 0.f), hidden - slack),
                                    level(distance + radius, hidden + slack)};
      };
      const auto all = due(body.center, body.radius);
      float rays = 0; // each by about its share, so that this has no steps
      for (int level = int(std::floor(all[0])); level <= int(std::ceil(all[1])); ++level) {
        const double spacing = std::exp2(double(level));
        // Not past where twice this spacing is due, however well it is seen.
        const double beyond = 2 * spacing / (detail * std::max(wide, 1e-3f));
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
            const float least = detail * reach(std::max(away - slack, 0.f)), most = detail * reach(away + slack);
            if (least >= 2 * spacing || std::max(most * 5.66f, .0015f * window.metre) <= .5 * spacing)
              continue;
            const auto here = due(p, slack);
            if (here[1] <= float(level) - .999f || here[0] >= float(level) + .999f)
              continue;
            rays += float(side * side) * std::clamp(1 - std::abs(.5f * (here[0] + here[1]) - float(level)), .1f, 1.f);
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
    // The wide bodies of a kind are one in this: a lake comes in many pieces, and
    // where two meet their light is to be as sharp on both sides.
    for (uint32_t kind = 0; kind < 32; ++kind) {
      float part = 0;
      for (const auto &grid : grids)
        if (grid.kind == kind && causticWide(grid.body->radius / window.metre) > 0)
          part += .24f * .75f * float(budget) * grid.weight / total; // (so many of a lake's rays count: two
                                                                     // spacings, and tiles partly out of reach)
      if (!(part > 0))
        continue;
      part = std::max(part, 64.f);
      const auto all = [&](float detail, bool keep) {
        float rays = 0;
        for (const auto &grid : grids)
          if (grid.kind == kind && causticWide(grid.body->radius / window.metre) > 0)
            rays += place(grid, grid.body->input->id << 8 | kind, detail, keep);
        return std::max(rays, 1.f);
      };
      const uint64_t key = ~uint64_t(kind);
      const auto held = details.find(key);
      CausticDetail now = held == details.end() ? CausticDetail{.01f} : held->second;
      float rays = all(now.detail, false);
      for (int i = 0; i < 16 && (held == details.end() || rays > 4 * part); ++i) {
        if (rays < 1.05f * part && rays > .95f * part)
          break;
        now.detail = std::clamp(now.detail * std::clamp(std::sqrt(rays / part), .3f, 3.f), 2e-4f, 4.f);
        rays = all(now.detail, false);
      }
      all(now.detail, true);
      // Toward what is due by a hundredth or two a frame.
      const float ratio = std::sqrt(rays / part);
      if (std::abs(ratio - 1) > .06f)
        now.detail = std::clamp(now.detail * std::clamp(ratio, .985f, 1.02f), 2e-4f, 4.f);
      used.try_emplace(key, now);
    }
    uint64_t last = 0;
    size_t start = 0; // the last grid's first tile
    for (const auto &grid : grids) {
      if (causticWide(grid.body->radius / window.metre) > 0)
        continue;
      const auto &in = *grid.body->input;
      // (The colours of a kind share theirs, and so their places.)
      const uint64_t key = (in.id * 0x9e3779b97f4a7c15ull ^ in.sub) << 5 | (grid.kind & 28);
      if (start < casters.size() && key == last) {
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
      CausticDetail now = held == details.end() ? CausticDetail{} : held->second;
      const float finest = .0015f * window.metre;
      // One spacing, and the same until it is far from what is due: nothing of
      // its light changes meanwhile. Then it is led to the next.
      const float ten = 10 * window.metre; // (causticSpacing's)
      const auto at = [&](float level) { return std::exp2(level) / ten; };
      const float least = std::ceil(std::log2(finest));
      const bool fresh = !(now.detail > 0);
      if (fresh)
        now.level = std::max(
            std::round(.5f * std::log2(float((grid.high[0] - grid.low[0]) * (grid.high[1] - grid.low[1])) / due)),
            least);
      for (int i = 0; i < 4; ++i) {
        const float off = .5f * std::log2(std::max(place(grid, key, at(now.level), false), 1.f) / due);
        const float next = std::max(now.level + std::round(off), least);
        if ((off > -.7f && off < .7f) || next == now.level)
          break;
        now.level = next;
      }
      const float level = fresh ? now.level : std::log2(now.detail * ten);
      now.detail =
          at(std::abs(level - now.level) > 1.5f ? now.level : level + std::clamp(now.level - level, -.03f, .03f));
      place(grid, key, now.detail, true);
      used.try_emplace(key, now);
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
