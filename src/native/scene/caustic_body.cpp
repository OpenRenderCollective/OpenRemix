#include "scene/caustic_body.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace remix::scene {
  namespace {
    constexpr size_t maxTriangles = 100000;
    // Game meshes are rarely perfectly closed: this share of open edges passes.
    constexpr float openEdges = .02f;
    // Thinner than this share of its longest side is a pane, which bends no light together.
    constexpr float paneThickness = .1f;

    CausticBody analyze(const Surface &surface) {
      const size_t triangles = surface.indices.size() / 3;
      if (triangles < 4 || triangles > maxTriangles || surface.vertices.empty())
        return {};
      float low[3], high[3];
      std::copy_n(surface.vertices[0].position, 3, low);
      std::copy_n(surface.vertices[0].position, 3, high);
      for (const auto &v : surface.vertices)
        for (int c = 0; c < 3; ++c) {
          if (!std::isfinite(v.position[c]))
            return {};
          low[c] = std::min(low[c], v.position[c]);
          high[c] = std::max(high[c], v.position[c]);
        }
      float size[3] = {high[0] - low[0], high[1] - low[1], high[2] - low[2]};
      const float longest = std::max({size[0], size[1], size[2]});
      if (!(longest > 0) || std::min({size[0], size[1], size[2]}) < paneThickness * longest)
        return {};
      // Vertices split for their UVs or normals are one point again: positions
      // rounded to a millionth of the size, 21 bits an axis.
      std::unordered_map<uint64_t, uint32_t> points;
      points.reserve(surface.vertices.size());
      std::vector<uint32_t> welded(surface.vertices.size());
      float radius2 = 0;
      for (size_t i = 0; i < welded.size(); ++i) {
        const auto &p = surface.vertices[i].position;
        uint64_t key = 0;
        float distance2 = 0;
        for (int c = 0; c < 3; ++c) {
          key = key << 21 | uint64_t(std::lround((p[c] - low[c]) / longest * 1e6f));
          const float d = p[c] - .5f * (low[c] + high[c]);
          distance2 += d * d;
        }
        radius2 = std::max(radius2, distance2);
        welded[i] = points.try_emplace(key, uint32_t(points.size())).first->second;
      }
      double area = 0, facing = 0;
      std::unordered_map<uint64_t, uint32_t> edges;
      edges.reserve(triangles * 3 / 2);
      for (size_t t = 0; t < triangles; ++t) {
        uint32_t v[3];
        for (int k = 0; k < 3; ++k) {
          if (surface.indices[t * 3 + k] >= welded.size())
            return {};
          v[k] = welded[surface.indices[t * 3 + k]];
        }
        if (v[0] == v[1] || v[1] == v[2] || v[2] == v[0])
          continue; // a pole's collapsed triangle
        float p[3][3], n[3];
        for (int k = 0; k < 3; ++k)
          for (int c = 0; c < 3; ++c)
            p[k][c] = surface.vertices[surface.indices[t * 3 + k]].position[c] - .5f * (low[c] + high[c]);
        for (int c = 0; c < 3; ++c) {
          const int d = (c + 1) % 3, e = (c + 2) % 3;
          n[c] = (p[1][d] - p[0][d]) * (p[2][e] - p[0][e]) - (p[1][e] - p[0][e]) * (p[2][d] - p[0][d]);
        }
        area += std::hypot(n[0], n[1], n[2]);
        // Over the edges' midpoints: at their middle alone, a block of two
        // triangles a side looks half round.
        for (int k = 0; k < 3; ++k) {
          const float *a = p[k], *b = p[(k + 1) % 3];
          const float m[3] = {a[0] + b[0], a[1] + b[1], a[2] + b[2]};
          const float out = std::hypot(m[0], m[1], m[2]);
          if (out > 0)
            facing += std::abs(n[0] * m[0] + n[1] * m[1] + n[2] * m[2]) / (3 * out);
        }
        for (int k = 0; k < 3; ++k) {
          const uint32_t a = v[k], b = v[(k + 1) % 3];
          ++edges[uint64_t(std::min(a, b)) << 32 | std::max(a, b)];
        }
      }
      size_t open = 0;
      for (const auto &[edge, uses] : edges)
        open += uses < 2;
      // A ball's faces all look straight out; a cube's .79 of the way.
      const float outward = area > 0 ? float(facing / area) : 0;
      return {!edges.empty() && float(open) <= openEdges * float(edges.size()), std::sqrt(radius2),
              std::clamp((outward - .85f) / .12f, 0.f, 1.f)};
    }
  } // namespace

  CausticBody causticBody(const Surface &surface) {
    auto &kept = surface.causticBody;
    auto state = kept.state.load(std::memory_order_acquire);
    if (!state) {
      const auto body = analyze(surface);
      kept.radius.store(body.radius, std::memory_order_relaxed);
      kept.round.store(body.round, std::memory_order_relaxed);
      state = body.solid ? 2 : 1;
      kept.state.store(state, std::memory_order_release);
    }
    return {state == 2, kept.radius.load(std::memory_order_relaxed), kept.round.load(std::memory_order_relaxed)};
  }
} // namespace remix::scene
