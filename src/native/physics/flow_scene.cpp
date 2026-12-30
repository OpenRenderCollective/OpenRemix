#include "physics/flow_scene.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace remix::physics {
  namespace {
    void apply(const float *m, const float *p, float *out) {
      for (int r = 0; r < 3; ++r)
        out[r] = m[r] * p[0] + m[4 + r] * p[1] + m[8 + r] * p[2] + m[12 + r];
    }
    // Separating axes of a triangle and a box (Akenine-Moller): the box's
    // axes, the triangle's normal and the nine edge cross products.
    bool triangleTouchesBox(const float *a, const float *b, const float *c, const FlowBounds &box) {
      float centre[3], half[3], v[3][3];
      for (int k = 0; k < 3; ++k) {
        centre[k] = (box.min[k] + box.max[k]) * .5f;
        half[k] = (box.max[k] - box.min[k]) * .5f;
        v[0][k] = a[k] - centre[k], v[1][k] = b[k] - centre[k], v[2][k] = c[k] - centre[k];
      }
      for (int k = 0; k < 3; ++k) {
        const float lo = std::min({v[0][k], v[1][k], v[2][k]}), hi = std::max({v[0][k], v[1][k], v[2][k]});
        if (lo > half[k] || hi < -half[k])
          return false;
      }
      float e[3][3];
      for (int k = 0; k < 3; ++k)
        e[0][k] = v[1][k] - v[0][k], e[1][k] = v[2][k] - v[1][k], e[2][k] = v[0][k] - v[2][k];
      auto separated = [&](const float axis[3]) {
        float lo = std::numeric_limits<float>::max(), hi = -lo;
        for (int i = 0; i < 3; ++i) {
          const float d = v[i][0] * axis[0] + v[i][1] * axis[1] + v[i][2] * axis[2];
          lo = std::min(lo, d), hi = std::max(hi, d);
        }
        const float r = half[0] * std::abs(axis[0]) + half[1] * std::abs(axis[1]) + half[2] * std::abs(axis[2]);
        return lo > r || hi < -r;
      };
      const float normal[3] = {e[0][1] * e[1][2] - e[0][2] * e[1][1], e[0][2] * e[1][0] - e[0][0] * e[1][2],
                               e[0][0] * e[1][1] - e[0][1] * e[1][0]};
      if (separated(normal))
        return false;
      for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 3; ++k) {
          float axis[3] = {};
          // unit k x edge i
          const int k1 = (k + 1) % 3, k2 = (k + 2) % 3;
          axis[k1] = -e[i][k2];
          axis[k2] = e[i][k1];
          if ((axis[0] != 0 || axis[1] != 0 || axis[2] != 0) && separated(axis))
            return false;
        }
      return true;
    }
  } // namespace

  FlowBounds transformBounds(const FlowBounds &local, const float *model) {
    FlowBounds out;
    for (int k = 0; k < 3; ++k)
      out.min[k] = std::numeric_limits<float>::max(), out.max[k] = -std::numeric_limits<float>::max();
    for (int corner = 0; corner < 8; ++corner) {
      const float p[3] = {corner & 1 ? local.max[0] : local.min[0], corner & 2 ? local.max[1] : local.min[1],
                          corner & 4 ? local.max[2] : local.min[2]};
      float w[3];
      apply(model, p, w);
      for (int k = 0; k < 3; ++k)
        out.min[k] = std::min(out.min[k], w[k]), out.max[k] = std::max(out.max[k], w[k]);
    }
    return out;
  }

  bool cropTriangles(const float *positions, size_t stride, size_t vertexCount, const uint32_t *indices,
                     size_t indexCount, int64_t vertexOffset, const float *model, const FlowBounds &region,
                     FlowTriangles &out, size_t limit) {
    for (size_t i = 0; i + 2 < indexCount; i += 3) {
      float w[3][3];
      bool valid = true;
      for (int c = 0; c < 3 && valid; ++c) {
        const int64_t index = int64_t(indices[i + c]) + vertexOffset;
        if (index < 0 || size_t(index) >= vertexCount) {
          valid = false;
          break;
        }
        apply(model, positions + size_t(index) * stride, w[c]);
        valid = std::isfinite(w[c][0]) && std::isfinite(w[c][1]) && std::isfinite(w[c][2]);
      }
      if (!valid || !triangleTouchesBox(w[0], w[1], w[2], region))
        continue;
      if (out.count() >= limit)
        return false;
      for (int c = 0; c < 3; ++c)
        out.positions.insert(out.positions.end(), w[c], w[c] + 3);
    }
    return true;
  }

  float castRay(const FlowTriangles &triangles, const float origin[3], const float direction[3], float reach) {
    float best = -1;
    const float *p = triangles.positions.data();
    for (size_t t = 0; t < triangles.count(); ++t, p += 9) {
      // Moller-Trumbore, both faces.
      float e1[3], e2[3], s[3];
      for (int k = 0; k < 3; ++k)
        e1[k] = p[3 + k] - p[k], e2[k] = p[6 + k] - p[k], s[k] = origin[k] - p[k];
      const float h[3] = {direction[1] * e2[2] - direction[2] * e2[1], direction[2] * e2[0] - direction[0] * e2[2],
                          direction[0] * e2[1] - direction[1] * e2[0]};
      const float det = e1[0] * h[0] + e1[1] * h[1] + e1[2] * h[2];
      if (std::abs(det) < 1e-12f)
        continue;
      const float inv = 1 / det;
      const float u = (s[0] * h[0] + s[1] * h[1] + s[2] * h[2]) * inv;
      if (u < 0 || u > 1)
        continue;
      const float q[3] = {s[1] * e1[2] - s[2] * e1[1], s[2] * e1[0] - s[0] * e1[2], s[0] * e1[1] - s[1] * e1[0]};
      const float v = (direction[0] * q[0] + direction[1] * q[1] + direction[2] * q[2]) * inv;
      if (v < 0 || u + v > 1)
        continue;
      const float t0 = (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]) * inv;
      if (t0 >= 0 && t0 <= reach && (best < 0 || t0 < best))
        best = t0;
    }
    return best;
  }
} // namespace remix::physics
