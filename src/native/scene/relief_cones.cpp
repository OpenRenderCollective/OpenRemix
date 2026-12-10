// Adapted from Remix Plus (RemixProjGroup/dxvk-remix) at 8086a7a1528 (MIT;
// LICENSE-sccr.txt): pom_cone_generate.comp.slang, pom_cone_coarse.comp.slang
// and PomConeMapManager's generation parameters.
//
// Cone ratios (GPU Gems 3, ch. 18). Depth d = 1 - height. The cone of texel p
// has its apex at (p, d(p)) and opens upwards; its ratio is in UV per unit of
// depth, capped at 1. A texel q above p bounds it by its conservative bound
// |q - p| / (d(p) - d(q)), or by its relaxed bound: the ray from (p, 0)
// through (q, d(q)) walked on while it stays inside the field to its exit E,
// |E - p| / (d(p) - E.depth), never below the conservative one.
// 1. Near field: texels within nearRadius of p (Chebyshev) get their relaxed
//    bound, at most raySteps one-texel steps (0: the conservative bound).
// 2. Square power-of-two maps: every other texel's conservative bound, by a
//    branch-and-bound search of the max-height pyramid. A cell N bounds every
//    texel in it by dist(p, N) / (d(p) - m(N)); cells are refined only while
//    that is below the stored cone's threshold, so the stored cone is exact.
// 3. Other maps: everything outside the window by (nearRadius + 1) texels /
//    d(p).
#include "scene/relief_cones.h"

namespace remix::scene::relief {
  namespace {
    int floorShift(int value, int shift) {
      return value >= 0 ? (value >> shift) : -((-value + (1 << shift) - 1) >> shift);
    }
    uint32_t log2Floor(uint32_t value) {
      uint32_t result = 0;
      while ((value >> (result + 1)) != 0)
        ++result;
      return result;
    }
    // A bound at or above this cannot change the stored (8-bit) cone.
    float pruneThreshold(float ratio) {
      const float stored = storedCone(ratio);
      return stored * stored * 1.0001f;
    }
    float nearField(const DepthField &field, int px, int py, float depthP, int radius, uint32_t raySteps, float ratio,
                    uint64_t *reads) {
      const float texelU = 1.f / float(field.width), texelV = 1.f / float(field.height);
      for (int dy = -radius; dy <= radius; ++dy)
        for (int dx = -radius; dx <= radius; ++dx) {
          if (dx == 0 && dy == 0)
            continue;
          const float depthQ = field.at(px + dx, py + dy);
          if (reads)
            ++*reads;
          const float span = float(std::max(std::abs(dx), std::abs(dy)));
          float t = 1;
          for (uint32_t i = 1; i <= raySteps; ++i) {
            const float tNext = 1 + float(i) / span, depthNext = tNext * depthQ;
            if (depthNext > 1)
              break;
            const int sx = px + int(std::floor(float(dx) * tNext + .5f));
            const int sy = py + int(std::floor(float(dy) * tNext + .5f));
            if (reads)
              ++*reads;
            if (field.at(sx, sy) > depthNext)
              break;
            t = tNext;
          }
          const float exitDepth = t * depthQ;
          if (exitDepth < depthP) {
            const float distance = std::hypot(float(dx) * t * texelU, float(dy) * t * texelV);
            ratio = std::min(ratio, distance / (depthP - exitDepth));
          }
        }
      return ratio;
    }
    float pyramidSearch(const std::vector<DepthField> &pyramid, int px, int py, float depthP, int nearRadius,
                        int topLevel, float ratio, int maxCells, uint64_t *reads) {
      const int width = int(pyramid[0].width);
      const float texelUv = 1.f / float(width);
      int windowFirstX, windowFirstY, windowLastX, windowLastY;
      if (nearRadius > 0) {
        // Every image within one texture width: a near texel's other images
        // still need their bound.
        windowFirstX = px - (width - 1);
        windowFirstY = py - (width - 1);
        windowLastX = px + (width - 1);
        windowLastY = py + (width - 1);
      } else {
        // The nearest image of each texel.
        windowFirstX = px - width / 2;
        windowFirstY = py - width / 2;
        windowLastX = windowFirstX + width - 1;
        windowLastY = windowFirstY + width - 1;
      }
      const int rootFirstX = floorShift(windowFirstX, topLevel), rootFirstY = floorShift(windowFirstY, topLevel);
      const int rootLastX = floorShift(windowLastX, topLevel), rootLastY = floorShift(windowLastY, topLevel);
      float threshold = pruneThreshold(ratio);
      int visits = 0;
      for (int iy = 0; iy < 3; ++iy) {
        const int rootY = iy == 0 ? 0 : (iy == 1 ? -1 : 1);
        if (rootY < rootFirstY || rootY > rootLastY)
          continue;
        for (int ix = 0; ix < 3; ++ix) {
          const int rootX = ix == 0 ? 0 : (ix == 1 ? -1 : 1);
          if (rootX < rootFirstX || rootX > rootLastX)
            continue;
          int cellX = rootX, cellY = rootY, level = topLevel;
          while (true) {
            const int size = 1 << level;
            const int firstX = cellX * size, firstY = cellY * size;
            const int lastX = firstX + size - 1, lastY = firstY + size - 1;
            bool descend = false;
            const bool nearTexel =
                level == 0 && std::abs(cellX - px) <= nearRadius && std::abs(cellY - py) <= nearRadius;
            if (lastX >= windowFirstX && lastY >= windowFirstY && firstX <= windowLastX && firstY <= windowLastY &&
                !nearTexel) {
              ++visits;
              if (reads)
                ++*reads;
              const float leastDepth = pyramid[size_t(level)].at(cellX, cellY);
              if (leastDepth < depthP) {
                const int nearestX = std::clamp(px, firstX, lastX), nearestY = std::clamp(py, firstY, lastY);
                const float bound =
                    std::hypot(float(nearestX - px) * texelUv, float(nearestY - py) * texelUv) / (depthP - leastDepth);
                if (bound < threshold) {
                  if (level > 0 && visits < maxCells)
                    descend = true;
                  else {
                    ratio = std::min(ratio, bound);
                    threshold = pruneThreshold(ratio);
                  }
                }
              }
            }
            if (descend) {
              --level;
              const int halfSize = 1 << level;
              cellX = 2 * cellX + (px >= firstX + halfSize ? 1 : 0);
              cellY = 2 * cellY + (py >= firstY + halfSize ? 1 : 0);
              continue;
            }
            // The next sibling, nearest p first, or up.
            while (level < topLevel) {
              const int halfSize = 1 << level;
              const int parentX = floorShift(cellX, 1), parentY = floorShift(cellY, 1);
              const int nearSideX = px >= parentX * 2 * halfSize + halfSize ? 1 : 0;
              const int nearSideY = py >= parentY * 2 * halfSize + halfSize ? 1 : 0;
              const int order = ((cellX - 2 * parentX) ^ nearSideX) | (((cellY - 2 * parentY) ^ nearSideY) << 1);
              if (order < 3) {
                const int next = order + 1;
                cellX = 2 * parentX + ((next & 1) ^ nearSideX);
                cellY = 2 * parentY + ((next >> 1) ^ nearSideY);
                break;
              }
              cellX = parentX;
              cellY = parentY;
              ++level;
            }
            if (level == topLevel)
              break;
          }
        }
      }
      return ratio;
    }
  } // namespace

  std::vector<DepthField> maxPyramid(const DepthField &field, uint32_t levels) {
    std::vector<DepthField> result{field};
    result.reserve(levels + 1);
    for (uint32_t level = 1; level <= levels; ++level) {
      const DepthField &source = result.back();
      DepthField next;
      next.width = std::max(source.width / 2, 1u);
      next.height = std::max(source.height / 2, 1u);
      next.depth.resize(size_t(next.width) * next.height);
      for (uint32_t y = 0; y < next.height; ++y)
        for (uint32_t x = 0; x < next.width; ++x) {
          float least = 1;
          for (uint32_t i = 0; i < 4; ++i) {
            const uint32_t sx = std::min(2 * x + (i & 1), source.width - 1);
            const uint32_t sy = std::min(2 * y + (i >> 1), source.height - 1);
            least = std::min(least, source.depth[size_t(sy) * source.width + sx]);
          }
          next.depth[size_t(y) * next.width + x] = least;
        }
      result.push_back(std::move(next));
    }
    return result;
  }

  GenerationParams generationParams(uint32_t width, uint32_t height, uint32_t nearRadius, uint32_t raySteps) {
    GenerationParams params;
    params.raySteps = std::min(raySteps, 64u);
    const uint32_t radius = std::clamp(nearRadius, 1u, 32u);
    if (width == height && width > 1 && (width & (width - 1)) == 0) {
      params.farLevels = log2Floor(width);
      params.nearRadius = params.raySteps > 0 ? radius : 0u;
    } else
      params.nearRadius = std::max(radius, minWindowRadius);
    return params;
  }

  float coneRatio(const std::vector<DepthField> &pyramid, const GenerationParams &params, int x, int y,
                  uint64_t *reads, int visits) {
    const DepthField &field = pyramid[0];
    const float texelU = 1.f / float(field.width), texelV = 1.f / float(field.height);
    const float depthP = field.at(x, y);
    if (reads)
      ++*reads;
    float ratio = 1;
    // A texel at the top has nothing above it.
    if (depthP <= 0)
      return ratio;
    const bool hasPyramid = params.farLevels > 0;
    const int nearRadius = hasPyramid && params.raySteps == 0 ? 0 : int(params.nearRadius);
    ratio = nearField(field, x, y, depthP, nearRadius, params.raySteps, ratio, reads);
    if (hasPyramid)
      ratio = pyramidSearch(pyramid, x, y, depthP, nearRadius, int(params.farLevels), ratio, visits, reads);
    else
      ratio = std::min(ratio, float(params.nearRadius + 1) * std::min(texelU, texelV) / depthP);
    return ratio;
  }

  bool coarseCones(uint32_t width, uint32_t height) {
    return width == height && (width & (width - 1)) == 0 && width >= coarseMinWidth;
  }

  std::vector<float> coarseRatios(const DepthField &field) {
    if (!coarseCones(field.width, field.height))
      return {};
    const uint32_t widthLog2 = log2Floor(field.width);
    return coarseRatios(field, std::max(coarseMinShift,
                                        widthLog2 > coarseMaxCellsLog2 ? widthLog2 - coarseMaxCellsLog2 : 0u));
  }

  std::vector<float> coarseRatios(const DepthField &field, uint32_t shift) {
    const uint32_t width = field.width, widthLog2 = log2Floor(width);
    if (width != field.height || (width & (width - 1)) || shift > widthLog2)
      return {};
    // The coarsest level is the first where the ring reaches a texture width.
    uint32_t topLevel = shift;
    while (topLevel < widthLog2 && (uint32_t(coarseRing) << topLevel) < width)
      ++topLevel;
    const auto pyramid = maxPyramid(field, topLevel);
    const int cellSize = 1 << shift, cells = int(width >> shift);
    const float texelUv = 1.f / float(width);
    // Per cell: the largest 8-neighbour depth difference over the pairs whose
    // first texel is in it, and its largest depth.
    std::vector<float> slopes(size_t(cells) * cells), deepests(size_t(cells) * cells);
    for (int cy = 0; cy < cells; ++cy)
      for (int cx = 0; cx < cells; ++cx) {
        float slope = 0, deepest = 0;
        for (int y = cy * cellSize; y < (cy + 1) * cellSize; ++y)
          for (int x = cx * cellSize; x < (cx + 1) * cellSize; ++x) {
            const float depth = field.at(x, y);
            deepest = std::max(deepest, depth);
            slope = std::max({slope, std::abs(depth - field.at(x + 1, y)), std::abs(depth - field.at(x, y + 1)),
                              std::abs(depth - field.at(x + 1, y + 1)), std::abs(depth - field.at(x - 1, y + 1))});
          }
        slopes[size_t(cy) * cells + cx] = slope;
        deepests[size_t(cy) * cells + cx] = deepest;
      }
    const auto wrapCell = [cells](int v) { return ((v % cells) + cells) % cells; };
    std::vector<float> cellRatios(size_t(cells) * cells, 1.f);
    for (int cy = 0; cy < cells; ++cy)
      for (int cx = 0; cx < cells; ++cx) {
        const float deepest = deepests[size_t(cy) * cells + cx];
        float ratio = 1;
        if (deepest > 0) {
          // The neighbouring cells: their steepest slope and least depth.
          float slope = 0, least = 1;
          for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx) {
              slope = std::max(slope, slopes[size_t(wrapCell(cy + dy)) * cells + size_t(wrapCell(cx + dx))]);
              least = std::min(least, pyramid[shift].at(cx + dx, cy + dy));
            }
          if (least < deepest && slope > 0)
            ratio = std::min(ratio, texelUv * std::max(1 / slope, 1 / (deepest - least)));
          // Rings of cells at every coarser level.
          const int firstX = cx * cellSize, firstY = cy * cellSize;
          const int lastX = firstX + cellSize - 1, lastY = firstY + cellSize - 1;
          const int inner = std::max(2, (coarseRing - 1) / 2 + 1);
          for (uint32_t level = shift; level <= topLevel; ++level) {
            const int up = int(level - shift), size = 1 << level;
            const int ancestorX = cx >> up, ancestorY = cy >> up;
            for (int oy = -coarseRing; oy <= coarseRing; ++oy)
              for (int ox = -coarseRing; ox <= coarseRing; ++ox) {
                if (std::max(std::abs(ox), std::abs(oy)) < inner)
                  continue;
                const int otherX = ancestorX + ox, otherY = ancestorY + oy;
                const float leastDepth = pyramid[level].at(otherX, otherY);
                if (leastDepth >= deepest)
                  continue;
                const int otherFirstX = otherX * size, otherFirstY = otherY * size;
                const int gapX = std::max({otherFirstX - lastX, firstX - (otherFirstX + size - 1), 0});
                const int gapY = std::max({otherFirstY - lastY, firstY - (otherFirstY + size - 1), 0});
                ratio = std::min(ratio, std::hypot(float(gapX), float(gapY)) * texelUv / (deepest - leastDepth));
              }
          }
        }
        cellRatios[size_t(cy) * cells + cx] = ratio;
      }
    std::vector<float> ratios(field.depth.size());
    for (uint32_t y = 0; y < field.height; ++y)
      for (uint32_t x = 0; x < field.width; ++x)
        ratios[size_t(y) * field.width + x] = cellRatios[size_t(y >> shift) * cells + (x >> shift)];
    return ratios;
  }
} // namespace remix::scene::relief
