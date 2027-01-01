#pragma once
#include "pathtrace/tlas_policy.h"
#include "scene/light_bvh.h"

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
    float area[4] = {};     // corner and size over the window, from its centre (a lamp's: causticLampCasters)
    uint32_t rays[4] = {};  // first, a side, their level (its float's bits), kind (causticMirrored...)
    uint32_t range[4] = {}; // first surface, surfaces, the tile's own number, detail (its float's bits)
  };
  static_assert(sizeof(CausticCaster) == 64);
  // What a grid's rays do: the colour they stand for (3: all), and
  constexpr uint32_t causticMirrored = 4, // their light counts once reflected,
      causticFirst = 8,                   // where they first meet the body,
      causticLater = 16,                  // or anywhere after that.
      causticOfLamp = 32;                 // They start at a lamp: bits 8 on its place, bits 24 on its cube's face.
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

  // A body's box as three slabs, each a unit axis and half its width.
  struct CausticSlabs {
    std::array<std::array<float, 3>, 3> axis{};
    float half[3] = {}, at[3] = {};
    int count = 0;
    explicit CausticSlabs(const CausticBody &body) {
      for (int k = 0; k < 3; ++k) {
        const auto &h = body.half[k], &a = body.half[(k + 1) % 3], &b = body.half[(k + 2) % 3];
        const float length = std::hypot(h[0], h[1], h[2]);
        std::array<float, 3> n{h[0], h[1], h[2]};
        if (!(length > 1e-4f * body.radius)) // (a flat body: across its other sides)
          for (size_t i = 0; i < 3; ++i)
            n[i] = a[(i + 1) % 3] * b[(i + 2) % 3] - a[(i + 2) % 3] * b[(i + 1) % 3];
        const float scale = std::hypot(n[0], n[1], n[2]);
        if (!(scale > 0))
          continue;
        for (float &x : n)
          x /= scale;
        axis[size_t(count)] = n;
        half[count] = length;
        at[count++] = n[0] * body.center[0] + n[1] * body.center[1] + n[2] * body.center[2];
      }
    }
    // Cuts from..to down to where p + t d is within the box made so much wider; false: nowhere.
    bool cut(const float p[3], const float d[3], float wider, float level, float &from, float &to) const {
      for (int k = 0; k < count; ++k) {
        const auto &n = axis[size_t(k)];
        const float offset = p[0] * n[0] + p[1] * n[1] + p[2] * n[2] - at[k];
        const float speed = d[0] * n[0] + d[1] * n[1] + d[2] * n[2], wide = half[k] + wider;
        if (std::abs(speed) < level) {
          if (std::abs(offset) > wide)
            return false;
          continue;
        }
        const float enter = (-wide - offset) / speed, leave = (wide - offset) / speed;
        from = std::max(from, std::min(enter, leave));
        to = std::min(to, std::max(enter, leave));
      }
      return from <= to;
    }
  };
  // The tiles of that size over low..high for which visit(x, y, size, whether it
  // is one of them) holds. It is asked about the larger squares around them
  // first, and where it says no, about nothing within: most of a fine grid is
  // never looked at, and a body that no ray meets costs next to nothing.
  template <class Visit> void causticTiles(const double low[2], const double high[2], double tile, const Visit &visit) {
    int depth = 0;
    double size = tile;
    for (const double all = std::max(high[0] - low[0], high[1] - low[1]); size < all && depth < 40; size *= 2)
      ++depth;
    const auto walk = [&](const auto &self, int64_t x, int64_t y, double side, int left) -> void {
      if (double(x) * side >= high[0] || double(y) * side >= high[1] || double(x + 1) * side <= low[0] ||
          double(y + 1) * side <= low[1] || !visit(x, y, side, left == 0) || !left)
        return;
      for (int k = 0; k < 4; ++k)
        self(self, x * 2 + (k & 1), y * 2 + (k >> 1), side * .5, left - 1);
    };
    for (int64_t y = int64_t(std::floor(low[1] / size)); double(y) * size < high[1]; ++y)
      for (int64_t x = int64_t(std::floor(low[0] / size)); double(x) * size < high[0]; ++x)
        walk(walk, x, y, size, depth);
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
    // The tiles of a grid at that detail, appended; returns how many rays count,
    // or some number above most.
    const auto place = [&](const Grid &grid, uint64_t key, float detail, bool keep, float most = 1e30f) {
      const auto &body = *grid.body;
      const CausticSlabs slabs(body);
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
        causticTiles(low, high, tile, [&](int64_t x, int64_t y, double tile, bool one) {
          if (rays > most || (keep && casters.size() >= causticCasterLimit))
            return false;
          // Where the sun's ray through its middle passes the body's box.
          const double q[2] = {(double(x) + .5) * tile, (double(y) + .5) * tile};
          std::array<float, 3> p{};
          for (size_t k = 0; k < 3; ++k)
            p[k] = float(q[0] * window.u[k] + q[1] * window.v[k] + double(along) * window.sun[k]);
          float from = -body.radius, to = body.radius;
          if (!slabs.cut(p.data(), window.sun.data(), .71f * float(tile), 1e-4f, from, to))
            return false;
          for (size_t k = 0; k < 3; ++k)
            p[k] += .5f * (from + to) * window.sun[k];
          // (By its distance alone first: what is out of view only adds to it, 2.5 at most.)
          const float slack = .71f * float(tile) + .5f * (to - from);
          const float away = std::hypot(p[0] - window.eye[0], p[1] - window.eye[1], p[2] - window.eye[2]);
          const float least = detail * reach(std::max(away - slack, 0.f)), coarsest = detail * reach(away + slack);
          if (least >= 2 * spacing || std::max(coarsest * 5.66f, .0015f * window.metre) <= .5 * spacing)
            return false;
          if (!one)
            return true;
          const auto here = due(p, slack);
          if (here[1] <= float(level) - .999f || here[0] >= float(level) + .999f)
            return false;
          rays += float(side * side) * std::clamp(1 - std::abs(.5f * (here[0] + here[1]) - float(level)), .1f, 1.f);
          if (!keep)
            return true;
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
          return true;
        });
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
            rays += place(grid, grid.body->input->id << 8 | kind, detail, keep, keep ? 1e30f : 16 * part);
        return std::max(rays, 1.f);
      };
      const uint64_t key = ~uint64_t(kind);
      const auto held = details.find(key);
      CausticDetail now = held == details.end() ? CausticDetail{.01f} : held->second;
      float rays = all(now.detail, false);
      for (int i = 0; i < 16 && (held == details.end() || rays > 4 * part); ++i) {
        if (rays <= 1 || (rays < 1.05f * part && rays > .95f * part))
          break; // (none: nothing to go by)
        now.detail = std::clamp(now.detail * std::clamp(std::sqrt(rays / part), .3f, 3.f), 2e-4f, 4.f);
        rays = all(now.detail, false);
      }
      all(now.detail, true);
      // Toward what is due by a hundredth or two a frame.
      const float ratio = std::sqrt(rays / part);
      if (rays > 1 && std::abs(ratio - 1) > .06f)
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
        const float rays = place(grid, key, at(now.level), false, 16 * due);
        if (!(rays > 0))
          break; // (no ray meets it, and finer ones would not)
        const float off = .5f * std::log2(rays / due);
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

  // A lamp whose light through and off the bodies is traced (caustics.glsl CausticLamp).
  struct CausticLamp {
    float position[3] = {}, radius = 0;
    float strength[3] = {}; // the light a square metre at a metre (world unit) gets, by causticLampUnit
    float share = 0;        // of its light that is traced; the rest passes glass as any sheet
    uint32_t emitter = 0;   // in the light tree
    float clearance = 0, reserved[2] = {};
  };
  static_assert(sizeof(CausticLamp) == 48);
  constexpr size_t causticLampLimit = 16;
  inline float causticLuminance(const float *c) { return .2126f * c[0] + .7152f * c[1] + .0722f * c[2]; }
  inline float causticSmoothstep(float low, float high, float x) {
    const float t = std::clamp((x - low) / (high - low), 0.f, 1.f);
    return t * t * (3 - 2 * t);
  }
  // How far a lamp's light is traced where it meets a body at p (caustics.glsl
  // causticLampReach): within 40 m of the camera, and not where it is next to
  // nothing beside the brightest light around.
  constexpr float causticLampLeast = .002f;
  // Whether a body is the lamp's own bulb or cover, all of it next to the lamp
  // (caustics.glsl causticLampOwn): that passes its light as any sheet does.
  inline bool causticLampOwn(const CausticBody &body, const float *lamp, float radius, float clearance, float metre) {
    return std::hypot(body.center[0] - lamp[0], body.center[1] - lamp[1], body.center[2] - lamp[2]) + body.radius <
           std::max({.2f * metre, 1.5f * radius, 1.2f * clearance});
  }
  inline float causticLampReach(const CausticLamp &lamp, const float eye[3], float metre, float fromEye,
                                float fromLamp) {
    (void)eye;
    return lamp.share * (1 - causticSmoothstep(.85f, 1.f, fromEye / (40 * metre))) *
           causticSmoothstep(causticLampLeast, 2 * causticLampLeast,
                             causticLuminance(lamp.strength) / std::max(fromLamp * fromLamp, 1e-12f));
  }
  // The lamps that matter most to what is around the camera. unit: what the
  // light is given in, the most of the sun's and of what any of them sheds on a
  // body. One more than there is room for would push another out at once:
  // the last fade as the next comes near them in strength.
  inline void causticLamps(const std::vector<scene::LightEmitter> &emitters, const std::vector<CausticBody> &bodies,
                           const float eye[3], float metre, float intensity, float sun, std::vector<CausticLamp> &lamps,
                           float &unit) {
    lamps.clear();
    unit = sun;
    std::vector<std::pair<float, CausticLamp>> found;
    const auto apart = [](const float *a, const float *b) { return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]); };
    for (size_t i = 0; i < emitters.size(); ++i) {
      const auto &e = emitters[i];
      if (e.radiance[3] != 0 || !(e.positionRadius[3] > 0) || !(causticLuminance(e.radiance) > 0))
        continue;
      CausticLamp lamp;
      std::copy_n(e.positionRadius, 3, lamp.position);
      lamp.radius = e.positionRadius[3];
      // (light_bvh.glsl: its radiance times radius over distance squared, times pi as eonPi.)
      for (int c = 0; c < 3; ++c)
        lamp.strength[c] = e.radiance[c] * lamp.radius * lamp.radius * intensity * 3.14159265f;
      lamp.emitter = uint32_t(i);
      lamp.clearance = e.corners[2][2];
      const float strength = causticLuminance(lamp.strength), range = e.corners[1][0];
      float best = 0;
      for (const auto &body : bodies) {
        if (!(body.radius > 0) || causticLampOwn(body, lamp.position, lamp.radius, lamp.clearance, metre))
          continue;
        const float away = apart(lamp.position, body.center.data()) - body.radius;
        const float near_by = apart(eye, body.center.data()) - body.radius;
        if (near_by > 40 * metre || (range > 0 && away > range))
          continue;
        // A cone that points past the body's sphere.
        if (e.directionCone[3] > -1 && away > 0) {
          float along = 0;
          for (int c = 0; c < 3; ++c)
            along += e.directionCone[c] * (body.center[c] - lamp.position[c]);
          const float centre = away + body.radius;
          if (std::acos(std::clamp(along / centre, -1.f, 1.f)) >
              std::acos(std::clamp(e.directionCone[3], -1.f, 1.f)) + std::asin(std::min(body.radius / centre, 1.f)))
            continue;
        }
        const float far_off = std::max(away, .5f * metre), seen = std::max(near_by, 0.f) / (15 * metre);
        const float light = strength / (far_off * far_off);
        unit = std::max(unit, light);
        best = std::max(best, light * std::min(body.radius / metre, 1.f) / (1 + seen * seen));
      }
      if (best > 0)
        found.emplace_back(best, lamp);
    }
    if (!(unit > 0))
      return;
    const size_t most = std::min(found.size(), causticLampLimit + 1);
    std::partial_sort(found.begin(), found.begin() + most, found.end(),
                      [](const auto &a, const auto &b) { return a.first > b.first; });
    const float next = found.size() > causticLampLimit ? found[causticLampLimit].first : 0;
    for (size_t i = 0; i < std::min(found.size(), causticLampLimit); ++i) {
      auto &lamp = found[i].second;
      lamp.share = next > 0 ? std::clamp(found[i].first / next - 1, 0.f, 1.f) : 1;
      for (float &c : lamp.strength)
        c /= unit;
      if (lamp.share > 0)
        lamps.push_back(lamp);
    }
  }
  // The faces of the cube about a lamp, over which its rays are spaced: the axis out, and the two across.
  struct CausticFace {
    std::array<float, 3> out{}, u{}, v{};
  };
  inline CausticFace causticFace(uint32_t face) { // as caustics.glsl
    CausticFace f;
    const uint32_t k = face >> 1;
    f.out[k] = face & 1 ? -1.f : 1.f;
    f.u[(k + 1) % 3] = 1;
    f.v[(k + 2) % 3] = 1;
    return f;
  }
  // Every lamp's rays to every body it reaches, as causticCasters': one spacing
  // (in the tangent of the angle) for each pair, kept until far from what is
  // due, at whole multiples of it over the lamp's cube. Appended to casters;
  // returns their rays.
  inline uint32_t causticLampCasters(const std::vector<CausticBody> &bodies, const std::vector<CausticLamp> &lamps,
                                     const std::vector<scene::LightEmitter> &emitters, const float eye[3], float metre,
                                     uint32_t budget, bool parted, bool reflected, std::vector<CausticCaster> &casters,
                                     CausticDetails &details) {
    struct Pair {
      const CausticBody *body;
      uint32_t lamp, kind;
      float weight, size; // size: the angle it takes up, about
    };
    std::vector<Pair> pairs;
    float total = 0;
    const auto apart = [](const float *a, const float *b) { return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]); };
    for (uint32_t l = 0; l < lamps.size(); ++l)
      for (const auto &body : bodies) {
        if (!(body.radius > 0) || causticLampOwn(body, lamps[l].position, lamps[l].radius, lamps[l].clearance, metre))
          continue;
        const float centre = apart(lamps[l].position, body.center.data()), away = std::max(centre - body.radius, 0.f);
        const float seen = std::max(apart(eye, body.center.data()) - body.radius, 0.f);
        const float reach = causticLampReach(lamps[l], eye, metre, seen, std::max(away, .05f * metre));
        const float range = emitters[lamps[l].emitter].corners[1][0];
        if (!(reach > 0) || (range > 0 && away > range))
          continue;
        const float light = causticLuminance(lamps[l].strength) / std::max(away * away, .25f * metre * metre);
        const float wide = causticWide(body.radius / metre), behind = seen / (15 * metre);
        const float weight = reach * std::clamp(std::sqrt(light), .1f, 1.f) *
                             std::sqrt(std::min(body.radius / metre, 4.f)) / (1 + behind * behind);
        const float size = std::min(body.radius / std::max(centre, 1e-6f), 1.5f);
        const uint8_t kinds = body.input->causticKinds;
        const bool bends = kinds & InstanceInput::causticBends, colours = parted && bends && wide <= 0;
        const auto add = [&](uint32_t kind, float share) {
          pairs.push_back({&body, l, kind, weight * share, size});
          total += weight * share;
        };
        if (bends)
          for (uint32_t colour = colours ? 0 : 3; colour < (colours ? 3u : 4u); ++colour)
            add(colour, colours ? .45f : 1.f);
        if (reflected && (kinds & InstanceInput::causticReflects)) {
          add(3 | causticMirrored | causticFirst, bends ? .3f - .2f * wide : 1.f);
          if (!(kinds & InstanceInput::causticOnce) || bends)
            for (uint32_t colour = colours ? 0 : 3; colour < (colours ? 3u : 4u); ++colour)
              add(colour | causticMirrored | causticLater, colours ? .12f : .25f - .2f * wide);
        }
      }
    const auto place = [&](const Pair &pair, int level, uint64_t key, float share, bool keep, float most = 1e30f) {
      const auto &body = *pair.body;
      const CausticSlabs slabs(body);
      const auto &lamp = lamps[pair.lamp];
      const auto &light = emitters[lamp.emitter];
      const double spacing = std::exp2(double(level));
      const float outer = light.directionCone[3] > -1 ? std::acos(std::clamp(light.directionCone[3], -1.f, 1.f)) : 4.f;
      float rays = 0;
      for (uint32_t face = 0; face < 6; ++face) {
        const auto f = causticFace(face);
        const auto dot = [](const auto &a, const auto &b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
        // Where the box's corners lie on the face: all of it if some are beside or behind the lamp.
        double low[2] = {1, 1}, high[2] = {-1, -1};
        bool whole = false, some = false;
        for (int corner = 0; corner < 8; ++corner) {
          float p[3];
          for (int c = 0; c < 3; ++c) {
            p[c] = body.center[c] - lamp.position[c];
            for (int side = 0; side < 3; ++side)
              p[c] += (corner >> side & 1 ? 1.f : -1.f) * body.half[side][c];
          }
          const float depth = dot(p, f.out);
          if (depth > 1e-3f * metre) {
            some = true;
            const double at[2] = {dot(p, f.u) / depth, dot(p, f.v) / depth};
            for (int k = 0; k < 2; ++k)
              low[k] = std::min(low[k], at[k]), high[k] = std::max(high[k], at[k]);
          } else
            whole = true;
        }
        if (!some)
          continue;
        double size = 0;
        for (int k = 0; k < 2; ++k) {
          low[k] = whole ? -1 : std::max(low[k] - 1e-4, -1.);
          high[k] = whole ? 1 : std::min(high[k] + 1e-4, 1.);
          size = std::max(size, high[k] - low[k]);
        }
        if (low[0] >= high[0] || low[1] >= high[1])
          continue;
        // (A power of two a side and at most the face's half, so that no tile lies across its edge.)
        const uint32_t side = uint32_t(std::clamp(std::exp2(std::ceil(std::log2(size / spacing))), 8., 16.));
        const double tile = spacing * side;
        const float farthest = body.radius + apart(lamp.position, body.center.data());
        causticTiles(low, high, tile, [&](int64_t x, int64_t y, double tile, bool one) {
          if (rays > most || (keep && casters.size() >= causticCasterLimit))
            return false;
          const double q[2] = {(double(x) + .5) * tile, (double(y) + .5) * tile};
          std::array<float, 3> d{};
          for (size_t c = 0; c < 3; ++c)
            d[c] = float(f.out[c] + q[0] * f.u[c] + q[1] * f.v[c]);
          const float length = std::sqrt(dot(d, d)), half = .7072f * float(tile);
          if (outer < 3.1f && std::acos(std::clamp(dot(d, light.directionCone) / length, -1.f, 1.f)) > outer + half)
            return false;
          // Whether the tile's middle ray passes the body's box, as far wider as the
          // tile is there: t times d is the place, and the tile t * half wide.
          float from = 0, to = 1e30f;
          if (!slabs.cut(lamp.position, d.data(), half * farthest, 1e-5f, from, to))
            return false;
          if (!one)
            return true;
          rays += float(side * side);
          if (!keep)
            return true;
          CausticCaster c;
          std::copy(body.center.begin(), body.center.end(), c.center);
          c.center[3] = body.radius;
          c.area[0] = float(double(x) * tile);
          c.area[1] = float(double(y) * tile);
          c.area[2] = float(tile);
          c.area[3] = share; // (of the two spacings' while it is led from one to the next)
          c.rays[1] = side;
          c.rays[3] = pair.kind | causticOfLamp | pair.lamp << 8 | face << 24;
          c.range[0] = body.input->customIndex;
          c.range[1] = body.input->causticSurfaces;
          c.range[2] = uint32_t(x) * 0x9e3779b1u ^ uint32_t(y) * 0x85ebca77u ^ uint32_t(level) * 0xc2b2ae3du ^
                       uint32_t(key >> 8) ^ face * 0x27d4eb2fu;
          casters.push_back(c);
          return true;
        });
      }
      return rays;
    };
    const size_t before = casters.size();
    CausticDetails used;
    for (const auto &pair : pairs) {
      const auto &in = *pair.body->input;
      // (A lamp is known by its place among the emitters, which it keeps while it stays.)
      const uint64_t key = ((in.id * 0x9e3779b97f4a7c15ull ^ in.sub) + lamps[pair.lamp].emitter * 0xd6e8feb86659fd93ull)
                               << 5 |
                           (pair.kind & 28);
      const float due = std::max(.75f * float(budget) * pair.weight / total, 64.f);
      constexpr float least = -12, most = -3;
      const auto known = used.find(key);
      CausticDetail now;
      if (known != used.end())
        now = known->second; // (another colour of the same)
      else {
        const auto held = details.find(key);
        const bool fresh = held == details.end();
        now = fresh ? CausticDetail{} : held->second;
        if (fresh)
          now.level = std::clamp(std::round(std::log2(2 * pair.size / std::sqrt(due))), least, most);
        for (int i = 0; i < 4; ++i) {
          const float rays = place(pair, int(now.level), key, 1, false, 16 * due);
          if (!(rays > 0))
            break; // (past the edge of its cone: finer rays would not meet it either)
          const float off = .5f * std::log2(rays / due);
          const float next = std::clamp(now.level + std::round(off), least, most);
          if ((off > -.7f && off < .7f) || next == now.level)
            break;
          now.level = next;
        }
        // detail: the spacing it is at, on its way to that.
        now.detail = fresh || std::abs(now.detail - now.level) > 1.5f
                         ? now.level
                         : now.detail + std::clamp(now.level - now.detail, -.05f, .05f);
        used.emplace(key, now);
      }
      const int low = int(std::floor(now.detail));
      const float part = now.detail - float(low);
      if (part < .999f)
        place(pair, low, key, 1 - part, true);
      if (part > .001f)
        place(pair, low + 1, key, part, true);
    }
    details = std::move(used);
    uint32_t rays = 0;
    for (size_t i = before; i < casters.size(); ++i)
      rays += casters[i].rays[1] * casters[i].rays[1];
    while (rays > budget * 2) {
      rays -= casters.back().rays[1] * casters.back().rays[1];
      casters.pop_back();
    }
    return rays;
  }
} // namespace remix::trace
