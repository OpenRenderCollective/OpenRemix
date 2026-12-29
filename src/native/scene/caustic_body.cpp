#include "scene/caustic_body.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace remix::scene {
  namespace {
    constexpr size_t maxTriangles = 100000;
    // Of the lines across a mesh that is not quite closed, the share that may
    // meet it an odd number of times. Walls open at their rims stay below a
    // quarter, single sheets (domes, tubes) are above two thirds.
    constexpr float oddLines = .4f;
    // Thinner than this share of its longest side is a pane, which bends no light together.
    constexpr float paneThickness = .1f;

    // Whether lines across the mesh go in and out of it, as through a body with
    // an inside: how many depths each meets it at. Faces at one place are one.
    bool hasInside(const Surface &surface, const float centre[3], float radius) {
      const size_t triangles = surface.indices.size() / 3;
      const int lines = int(std::clamp<size_t>(4000000 / triangles, 32, 96));
      int met = 0, odd = 0;
      std::vector<float> depths;
      const auto cross = [](const float a[3], const float b[3], float out[3]) {
        for (int c = 0; c < 3; ++c)
          out[c] = a[(c + 1) % 3] * b[(c + 2) % 3] - a[(c + 2) % 3] * b[(c + 1) % 3];
      };
      const auto dot = [](const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
      for (int i = 0; i < lines; ++i) {
        // Directions over a sphere (a spiral), places over a disc (R2).
        const float z = 1 - 2 * (float(i) + .5f) / float(lines), turn = float(i) * 2.399963f;
        const float side = std::sqrt(1 - z * z), d[3] = {side * std::cos(turn), side * std::sin(turn), z};
        const float axis[3] = {std::abs(d[0]) < .6f ? 1.f : 0.f, std::abs(d[0]) < .6f ? 0.f : 1.f, 0};
        float u[3], v[3], origin[3];
        cross(d, axis, u);
        const float length = std::sqrt(dot(u, u));
        for (float &x : u)
          x /= length;
        cross(d, u, v);
        const float out = radius * std::sqrt(std::fmod(float(i) * .7548776662f + .5f, 1.f));
        const float around = 6.2831853f * std::fmod(float(i) * .5698402910f + .5f, 1.f);
        for (int c = 0; c < 3; ++c)
          origin[c] = centre[c] + out * (std::cos(around) * u[c] + std::sin(around) * v[c]) - 2 * radius * d[c];
        depths.clear();
        for (size_t t = 0; t < triangles; ++t) {
          const float *a = surface.vertices[surface.indices[t * 3]].position;
          const float *b = surface.vertices[surface.indices[t * 3 + 1]].position;
          const float *e = surface.vertices[surface.indices[t * 3 + 2]].position;
          const float e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {e[0] - a[0], e[1] - a[1], e[2] - a[2]};
          const float from[3] = {origin[0] - a[0], origin[1] - a[1], origin[2] - a[2]};
          float h[3], q[3];
          cross(d, e2, h);
          const float determinant = dot(e1, h);
          if (determinant == 0)
            continue;
          const float x = dot(from, h) / determinant;
          if (!(x >= 0 && x <= 1))
            continue;
          cross(from, e1, q);
          const float y = dot(d, q) / determinant;
          if (y >= 0 && x + y <= 1)
            depths.push_back(dot(e2, q) / determinant);
        }
        if (depths.empty())
          continue;
        std::sort(depths.begin(), depths.end());
        int layers = 1;
        for (size_t k = 1; k < depths.size(); ++k)
          layers += depths[k] - depths[k - 1] > 1e-3f * radius;
        ++met;
        odd += layers & 1;
      }
      return met && float(odd) <= oddLines * float(met);
    }

    CausticBody analyze(const Surface &surface) {
      const size_t triangles = surface.indices.size() / 3;
      if (!triangles || triangles > maxTriangles || surface.vertices.empty())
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
      if (!(longest > 0))
        return {};
      const bool pane = std::min({size[0], size[1], size[2]}) < paneThickness * longest;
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
      size_t faces = 0, twins = 0; // twins: triangles over another, as a sheet drawn from both sides has
      std::unordered_set<uint64_t> seen;
      seen.reserve(triangles);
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
        uint32_t corners[3] = {v[0], v[1], v[2]};
        std::sort(corners, corners + 3);
        ++faces; // (up to 3 x 100000 points: 21 bits each)
        twins += !seen.insert(uint64_t(corners[0]) << 42 | uint64_t(corners[1]) << 21 | corners[2]).second;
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
      if (!faces)
        return {};
      const float radius = std::sqrt(radius2);
      const float centre[3] = {.5f * (low[0] + high[0]), .5f * (low[1] + high[1]), .5f * (low[2] + high[2])};
      const bool solid = twins * 4 < faces && (!open || hasInside(surface, centre, radius));
      return {solid, pane, radius, solid && !pane ? std::clamp((outward - .85f) / .12f, 0.f, 1.f) : 0};
    }
  } // namespace

  CausticBody causticBody(const Surface &surface) {
    auto &kept = surface.causticBody;
    auto state = kept.state.load(std::memory_order_acquire);
    if (!state) {
      const auto body = analyze(surface);
      kept.radius.store(body.radius, std::memory_order_relaxed);
      kept.round.store(body.round, std::memory_order_relaxed);
      state = uint8_t(1 | uint8_t(body.solid) << 1 | uint8_t(body.pane) << 2);
      kept.state.store(state, std::memory_order_release);
    }
    return {(state & 2) != 0, (state & 4) != 0, kept.radius.load(std::memory_order_relaxed),
            kept.round.load(std::memory_order_relaxed)};
  }
} // namespace remix::scene
