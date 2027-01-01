// Adapted from Remix Plus (RemixProjGroup/dxvk-remix) at 6c07677fd38, by
// TommyCreo21: src/dxvk/shaders/rtx/pass/pom_cone/pom_cone_copy.comp.slang
// (MIT; LICENSE-sccr.txt).
#include "scene/relief_edges.h"
#include <algorithm>
#include <cmath>

namespace remix::scene::relief {
  namespace {
    float slopeOf(float degrees, float depth, uint32_t widest) {
      return std::tan(std::clamp(degrees, 1.f, 89.f) * .01745329252f) / (depth * float(widest));
    }
    uint32_t wrap(int64_t x, uint32_t size) {
      const int64_t n = size;
      return uint32_t(((x % n) + n) % n);
    }
  } // namespace

  EdgeParams edgeParams(const Edges &edges, float depth, uint32_t width, uint32_t height) {
    EdgeParams params;
    const uint32_t widest = std::max(width, height);
    if (!(depth > 0) || !std::isfinite(depth) || !widest)
      return params;
    if (edges.soften) {
      params.step = std::max(slopeOf(edges.maxAngle, depth, widest), 1e-6f);
      params.curve = std::max(edges.curve, .05f);
      params.minHeight = std::max(edges.minHeight, 0.f);
      params.cut = std::clamp(edges.cut, 0.f, 1.f);
      params.radius = uint32_t(std::min(std::ceil(1 / params.step), 128.f));
    }
    if (edges.smooth) {
      params.slope = slopeOf(edges.smoothAngle, depth, widest);
      params.smoothRadius = std::clamp(edges.smoothRadius, 1u, 32u);
    }
    return params;
  }

  float edgeDrop(const EdgeParams &params, uint32_t texels) {
    return std::pow(params.step * float(texels), params.curve);
  }

  namespace {
    void soften(std::vector<float> &heights, uint32_t width, uint32_t height, const EdgeParams &params,
                const Rows &rows) {
      std::vector<float> drop(params.radius + 1);
      for (uint32_t i = 0; i <= params.radius; ++i)
        drop[i] = edgeDrop(params, i);
      // Two envelopes, along rows, then along columns: `fill`, the highest
      // neighbour less its drop, raises the foot of an edge; `low`, the lowest
      // plus its drop, takes its top away.
      const bool filled = params.cut < 1, lowered = params.cut > 0;
      std::vector<float> fill(filled ? heights.size() : 0), low(lowered ? heights.size() : 0);
      rows(height, [&](size_t y) {
        const float *in = heights.data() + y * width;
        // The row with `radius` texels of its tiled neighbours on either side.
        std::vector<float> wide(width + 2 * size_t(params.radius));
        for (size_t x = 0; x < wide.size(); ++x)
          wide[x] = in[wrap(int64_t(x) - params.radius, width)];
        const float *at = wide.data() + params.radius;
        float *up = filled ? fill.data() + y * width : nullptr, *down = lowered ? low.data() + y * width : nullptr;
        if (up)
          std::copy(in, in + width, up);
        if (down)
          std::copy(in, in + width, down);
        for (uint32_t o = 1; o <= params.radius && drop[o] < 1; ++o) {
          const float d = drop[o], *left = at - o, *right = at + o;
          if (up)
            for (uint32_t x = 0; x < width; ++x)
              up[x] = std::max(up[x], std::max(left[x], right[x]) - d);
          if (down)
            for (uint32_t x = 0; x < width; ++x)
              down[x] = std::min(down[x], std::min(left[x], right[x]) + d);
        }
      });
      std::vector<float> out(heights.size());
      rows(height, [&](size_t y) {
        std::vector<float> up(filled ? width : 0), down(lowered ? width : 0);
        if (filled)
          std::copy_n(fill.data() + y * width, width, up.data());
        if (lowered)
          std::copy_n(low.data() + y * width, width, down.data());
        for (uint32_t o = 1; o <= params.radius && drop[o] < 1; ++o) {
          const float d = drop[o];
          const size_t above = size_t(wrap(int64_t(y) - o, height)) * width,
                       below = size_t(wrap(int64_t(y) + o, height)) * width;
          if (filled)
            for (uint32_t x = 0; x < width; ++x)
              up[x] = std::max(up[x], std::max(fill[above + x], fill[below + x]) - d);
          if (lowered)
            for (uint32_t x = 0; x < width; ++x)
              down[x] = std::min(down[x], std::min(low[above + x], low[below + x]) + d);
        }
        for (uint32_t x = 0; x < width; ++x) {
          const float h = heights[y * width + x];
          const float raised = filled ? std::max(h, up[x] - params.minHeight) : h;
          const float cut = lowered ? std::min(h, down[x] + params.minHeight) : h;
          out[y * width + x] = std::clamp(h + (raised - h) * (1 - params.cut) + (cut - h) * params.cut, 0.f, 1.f);
        }
      });
      heights = std::move(out);
    }

    // Steep texels take the mean along their side (across the gradient), so a
    // side keeps its place and height and loses the grooves down it.
    void smooth(std::vector<float> &heights, uint32_t width, uint32_t height, const EdgeParams &params,
                const Rows &rows) {
      std::vector<float> out(heights.size());
      const auto at = [&](int64_t x, int64_t y) { return heights[size_t(wrap(y, height)) * width + wrap(x, width)]; };
      const auto filtered = [&](float x, float y) {
        const float x0 = std::floor(x), y0 = std::floor(y), fx = x - x0, fy = y - y0;
        const auto ix = int64_t(x0), iy = int64_t(y0);
        const float top = at(ix, iy) + (at(ix + 1, iy) - at(ix, iy)) * fx;
        const float bottom = at(ix, iy + 1) + (at(ix + 1, iy + 1) - at(ix, iy + 1)) * fx;
        return top + (bottom - top) * fy;
      };
      rows(height, [&](size_t row) {
        const auto y = int64_t(row);
        for (int64_t x = 0; x < int64_t(width); ++x) {
          const float h = heights[row * width + size_t(x)];
          const float gx = .5f * (at(x + 1, y) - at(x - 1, y)), gy = .5f * (at(x, y + 1) - at(x, y - 1));
          const float slope = std::hypot(gx, gy);
          float wall = std::clamp((slope - .5f * params.slope) / (.5f * params.slope), 0.f, 1.f);
          wall *= wall * (3 - 2 * wall);
          float value = h;
          if (wall > 0) {
            const float ax = -gy / slope, ay = gx / slope;
            float sum = h;
            for (uint32_t k = 1; k <= params.smoothRadius; ++k)
              sum += filtered(float(x) + ax * float(k), float(y) + ay * float(k)) +
                     filtered(float(x) - ax * float(k), float(y) - ay * float(k));
            value = h + (sum / float(2 * params.smoothRadius + 1) - h) * wall;
          }
          out[row * width + size_t(x)] = std::clamp(value, 0.f, 1.f);
        }
      });
      heights = std::move(out);
    }
  } // namespace

  void editEdges(std::vector<float> &heights, uint32_t width, uint32_t height, const EdgeParams &params,
                 const Rows &rows) {
    if (heights.size() != size_t(width) * height || heights.empty())
      return;
    if (params.step > 0)
      soften(heights, width, height, params, rows);
    if (params.slope > 0)
      smooth(heights, width, height, params, rows);
  }

  std::vector<float> halveHeights(const std::vector<float> &heights, uint32_t width, uint32_t height) {
    const uint32_t w = std::max(1u, width / 2), h = std::max(1u, height / 2);
    std::vector<float> out(size_t(w) * h);
    for (uint32_t y = 0; y < h; ++y)
      for (uint32_t x = 0; x < w; ++x) {
        const size_t x0 = std::min(2 * x, width - 1), x1 = std::min(2 * x + 1, width - 1);
        const size_t y0 = size_t(std::min(2 * y, height - 1)) * width,
                     y1 = size_t(std::min(2 * y + 1, height - 1)) * width;
        out[size_t(y) * w + x] = .25f * (heights[y0 + x0] + heights[y0 + x1] + heights[y1 + x0] + heights[y1 + x1]);
      }
    return out;
  }
} // namespace remix::scene::relief
