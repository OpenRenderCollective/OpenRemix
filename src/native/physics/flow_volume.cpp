#include "physics/flow_volume.h"
#include <NvFlowBrickVolume.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <numeric>
#include <unordered_map>

namespace remix::physics {
  namespace {
    uint64_t brickKey(int32_t x, int32_t y, int32_t z) {
      // 21 bits a coordinate.
      return (uint64_t(uint32_t(x) & 0x1fffff) << 42) | (uint64_t(uint32_t(y) & 0x1fffff) << 21) |
             uint64_t(uint32_t(z) & 0x1fffff);
    }

    struct Cluster {
      int32_t lo[3], hi[3]; // bricks, inclusive
      uint64_t volume() const {
        return uint64_t(hi[0] - lo[0] + 1) * uint64_t(hi[1] - lo[1] + 1) * uint64_t(hi[2] - lo[2] + 1);
      }
      Cluster merged(const Cluster &o) const {
        Cluster c;
        for (int a = 0; a < 3; ++a)
          c.lo[a] = std::min(lo[a], o.lo[a]), c.hi[a] = std::max(hi[a], o.hi[a]);
        return c;
      }
      bool touches(const Cluster &o) const {
        for (int a = 0; a < 3; ++a)
          if (lo[a] > o.hi[a] + 1 || o.lo[a] > hi[a] + 1)
            return false;
        return true;
      }
    };

    uint32_t findRoot(std::vector<uint32_t> &parent, uint32_t i) {
      while (parent[i] != i)
        i = parent[i] = parent[parent[i]];
      return i;
    }
  } // namespace

  bool buildFlowVolume(const uint32_t *data, size_t words, float cellSize, const FlowVolumeLimits &limits,
                       scene::FlowVolume &volume) {
    volume = {};
    int complete = 0;
    const uint32_t count = NvFlowBricks_count(data, words, &complete);
    if (!complete)
      return false;
    if (count == 0)
      return true;
    std::vector<NvFlowBrick> bricks(count);
    std::unordered_map<uint64_t, uint32_t> slot;
    slot.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
      bricks[i] = NvFlowBricks_get(data, i);
      slot.emplace(brickKey(bricks[i].x, bricks[i].y, bricks[i].z), i);
    }
    // The bricks grouped where they touch.
    std::vector<uint32_t> parent(count);
    std::iota(parent.begin(), parent.end(), 0u);
    for (uint32_t k = 0; k < count; ++k)
      for (int n = 0; n < 27; ++n) {
        const auto it =
            slot.find(brickKey(bricks[k].x + n % 3 - 1, bricks[k].y + n / 3 % 3 - 1, bricks[k].z + n / 9 - 1));
        if (it == slot.end())
          continue;
        const uint32_t a = findRoot(parent, k), b = findRoot(parent, it->second);
        if (a != b)
          parent[std::max(a, b)] = std::min(a, b);
      }
    std::unordered_map<uint32_t, Cluster> byRoot;
    for (uint32_t k = 0; k < count; ++k) {
      const Cluster one = {{bricks[k].x, bricks[k].y, bricks[k].z}, {bricks[k].x, bricks[k].y, bricks[k].z}};
      const auto [it, added] = byRoot.try_emplace(findRoot(parent, k), one);
      if (!added)
        it->second = it->second.merged(one);
    }
    std::vector<Cluster> clusters;
    for (auto &[root, cluster] : byRoot)
      clusters.push_back(cluster);
    // Boxes must not overlap (the tracer would count a cell twice): those
    // that do, and the cheapest pairs past the slots, become one.
    const size_t maxBoxes = std::clamp(limits.maxBoxes, 1u, scene::flowVolumeSlots);
    for (bool merging = true; merging;) {
      merging = false;
      for (size_t i = 0; i < clusters.size() && !merging; ++i)
        for (size_t j = i + 1; j < clusters.size() && !merging; ++j)
          if (clusters[i].touches(clusters[j])) {
            clusters[i] = clusters[i].merged(clusters[j]);
            clusters.erase(clusters.begin() + j);
            merging = true;
          }
      if (!merging && clusters.size() > maxBoxes) {
        size_t bi = 0, bj = 1;
        uint64_t best = UINT64_MAX;
        for (size_t i = 0; i < clusters.size(); ++i)
          for (size_t j = i + 1; j < clusters.size(); ++j) {
            const uint64_t growth =
                clusters[i].merged(clusters[j]).volume() - clusters[i].volume() - clusters[j].volume();
            if (growth < best)
              best = growth, bi = i, bj = j;
          }
        clusters[bi] = clusters[bi].merged(clusters[bj]);
        clusters.erase(clusters.begin() + bj);
        merging = true;
      }
    }
    // Stable order (by position), so a box keeps its slot while it lives.
    std::sort(clusters.begin(), clusters.end(), [](const Cluster &a, const Cluster &b) {
      return std::lexicographical_compare(a.lo, a.lo + 3, b.lo, b.lo + 3);
    });
    // The bricks' temperatures, 0 to their maximum in 256 steps, as they glow:
    // (t * scale) with the contrast folded in.
    const auto table = scene::flowEmissionTable(limits.emission);
    const float contrast = std::max(limits.temperatureContrast, .01f);
    std::array<float, 256> curve;
    for (int i = 0; i < 256; ++i)
      curve[i] = std::pow(float(i) / 255.f, contrast);
    const float metres = cellSize * limits.metersPerUnit, cellVolume = metres * metres * metres;
    for (const auto &cluster : clusters) {
      if (cluster.volume() > limits.maxBoxBricks)
        continue;
      scene::FlowVolumeBox box;
      box.contrast = contrast;
      box.offset = uint32_t(volume.cells.size());
      for (int a = 0; a < 3; ++a) {
        box.dims[a] = uint32_t(cluster.hi[a] - cluster.lo[a] + 1);
        box.min[a] = float(cluster.lo[a] * 8) * cellSize;
        box.max[a] = float((cluster.hi[a] + 1) * 8) * cellSize;
      }
      // (No brick starts at a word its map has another meaning for.)
      volume.cells.resize(box.offset + std::max<size_t>(cluster.volume(), scene::flowBrickNear + 1),
                          scene::flowBrickFar);
      double weight = 0, centre[3] = {}, spread = 0, power[3] = {}, smoke = 0;
      uint64_t held = 0;
      for (const auto &brick : bricks) {
        const int32_t at[3] = {brick.x, brick.y, brick.z};
        int32_t p[3];
        bool inside = true;
        for (int a = 0; a < 3; ++a) {
          p[a] = at[a] - cluster.lo[a];
          inside &= p[a] >= 0 && p[a] < int32_t(box.dims[a]);
        }
        if (!inside)
          continue;
        ++held;
        auto map = [&](int32_t x, int32_t y, int32_t z) -> uint32_t & {
          return volume.cells[box.offset + (size_t(z) * box.dims[1] + size_t(y)) * box.dims[0] + size_t(x)];
        };
        // The empty bricks around it: a filter's footprint reaches in from them.
        for (int32_t z = std::max(p[2] - 1, 0); z <= std::min(p[2] + 1, int32_t(box.dims[2]) - 1); ++z)
          for (int32_t y = std::max(p[1] - 1, 0); y <= std::min(p[1] + 1, int32_t(box.dims[1]) - 1); ++y)
            for (int32_t x = std::max(p[0] - 1, 0); x <= std::min(p[0] + 1, int32_t(box.dims[0]) - 1); ++x)
              map(x, y, z) = std::max(map(x, y, z), scene::flowBrickNear);
        map(p[0], p[1], p[2]) = uint32_t(volume.cells.size()) - box.offset;
        const float hottest = std::pow(std::max(brick.maxTemperature, 0.f), contrast) * limits.temperatureScale;
        const size_t first = volume.cells.size();
        volume.cells.resize(first + scene::flowBrickWords);
        std::memcpy(&volume.cells[first], &brick.maxSmoke, 4);
        std::memcpy(&volume.cells[first + 1], &hottest, 4);
        std::memcpy(&volume.cells[first + 2], brick.cells, NV_FLOW_BRICK_CELLS * 4);
        uint64_t roots = 0;
        for (uint32_t n = 0; n < NV_FLOW_BRICK_CELLS; ++n) {
          const uint64_t root = brick.cells[n] & 1023u;
          roots += root * root;
        }
        smoke += double(roots) / (1023. * 1023.) * brick.maxSmoke;
        if (hottest <= limits.emission.ignition)
          continue;
        for (uint32_t n = 0; n < NV_FLOW_BRICK_CELLS; ++n) {
          const float t = curve[(brick.cells[n] >> 10) & 255u] * hottest;
          if (t <= limits.emission.ignition)
            continue;
          const auto e = scene::flowEmissionAt(table, limits.emission.temperatureMax, t);
          const double w = (e[0] * .2126 + e[1] * .7152 + e[2] * .0722) * cellVolume;
          const uint32_t local[3] = {n & 7u, (n >> 3) & 7u, n >> 6};
          weight += w;
          for (int a = 0; a < 3; ++a) {
            const double q = (at[a] * 8 + double(local[a]) + .5) * cellSize;
            centre[a] += w * q;
            spread += w * q * q;
            power[a] += e[a] * cellVolume;
          }
        }
      }
      box.meanSmoke = float(smoke / double(std::max<uint64_t>(held, 1) * NV_FLOW_BRICK_CELLS));
      scene::FlowVolume::Glow glow;
      if (weight > 0) {
        double c2 = 0;
        for (int a = 0; a < 3; ++a) {
          glow.centre[a] = float(centre[a] / weight);
          c2 += (centre[a] / weight) * (centre[a] / weight);
          glow.power[a] = float(power[a]);
        }
        glow.radius = float(std::sqrt(std::max(spread / weight - c2, 0.0)));
      }
      volume.boxes.push_back(box);
      volume.glows.push_back(glow);
    }
    return true;
  }
} // namespace remix::physics
