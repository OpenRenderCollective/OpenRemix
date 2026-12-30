#include "physics/flow_volume.h"
#include <NvFlowBrickVolume.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <numeric>
#include <unordered_map>

namespace remix::physics {
  float flowRoom(const std::vector<scene::VolumeSource> &sources, float metersPerUnit, uint32_t upAxis, float scale,
                 float spread, float rise) {
    constexpr float side = .5f; // columns of ground, metres
    const int up = int(std::min(upAxis, 2u)), x = (up + 1) % 3, y = (up + 2) % 3;
    std::unordered_map<uint64_t, std::pair<float, float>> columns;
    for (const auto &source : sources) {
      const float at[3] = {source.position[0] * metersPerUnit, source.position[1] * metersPerUnit,
                           source.position[2] * metersPerUnit};
      const float radius = std::min(source.radius * metersPerUnit * scale + spread, 10.f);
      if (!std::isfinite(at[0] + at[1] + at[2] + radius) || std::abs(at[x]) > 1e6f || std::abs(at[y]) > 1e6f)
        continue;
      const int reach = int(std::ceil(radius / side));
      const int cx = int(std::floor(at[x] / side)), cy = int(std::floor(at[y] / side));
      for (int i = -reach; i <= reach; ++i)
        for (int j = -reach; j <= reach; ++j) {
          const float dx = (float(cx + i) + .5f) * side - at[x], dy = (float(cy + j) + .5f) * side - at[y];
          if (dx * dx + dy * dy > radius * radius)
            continue;
          const auto [it, added] = columns.try_emplace(uint64_t(uint32_t(cx + i)) << 32 | uint32_t(cy + j),
                                                       at[up] - radius, at[up] + radius);
          if (!added)
            it->second = {std::min(it->second.first, at[up] - radius), std::max(it->second.second, at[up] + radius)};
        }
    }
    double room = 0;
    for (const auto &[key, span] : columns)
      room += double(span.second - span.first + rise) * side * side;
    return float(room);
  }

  float flowCells(float room, float finest, uint32_t maxBlocks, float current) {
    constexpr float step = 1.25f, most = 4;
    constexpr double blockCells = 32 * 16 * 16;
    const float needed = float(std::cbrt(std::max(room, 0.f) / (blockCells * std::max(maxBlocks / 3, 1u))));
    float cells = finest;
    while (cells < needed && cells * step <= finest * most)
      cells *= step;
    // Another size starts the grid anew, and every fire in it with it: kept
    // while a size finer than wanted (a third of the blocks is what is aimed
    // at), or a good deal coarser. Flickering flames went back and forth.
    if (current >= finest && cells < current * step * 1.01f && current < cells * step * step * step * step * .99f)
      return current;
    return cells;
  }

  float flowKeptCells(float wanted, float current, uint32_t blocks, uint32_t maxBlocks, double seconds,
                      double &crowded) {
    crowded = double(blocks) > double(maxBlocks) * .9 ? crowded + seconds : 0;
    return current > 0 && wanted > current && crowded < 2 ? current : wanted;
  }

  float flowFadeShare(float fade, float crowded) {
    return 1 - (1 - std::clamp(fade, 0.f, .99f)) * std::exp(-1.75f * crowded * crowded);
  }

  bool flowCalm(const scene::PhysicsFrame &frame, const float *eye, const float *clip, float distance) {
    const float metres = std::max(frame.metersPerUnit, 1e-6f);
    // A sphere the camera sees, and near it.
    auto seen = [&](const float (&centre)[3], float radius) {
      if (eye) {
        float squared = 0;
        for (int k = 0; k < 3; ++k)
          squared += (centre[k] - eye[k]) * (centre[k] - eye[k]);
        if ((std::sqrt(squared) - radius) * metres > distance)
          return false;
      }
      if (!clip)
        return true;
      // The planes left, right, below, above and behind: w + x >= 0, ...
      for (int plane = 0; plane < 5; ++plane) {
        float n[4];
        for (int k = 0; k < 4; ++k)
          n[k] = clip[k * 4 + 3] + (plane == 4 ? 0.f : (plane & 1 ? -1.f : 1.f) * clip[k * 4 + plane / 2]);
        const float length = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (n[0] * centre[0] + n[1] * centre[1] + n[2] * centre[2] + n[3] < -radius * length)
          return false;
      }
      return true;
    };
    // (Smoke spreads past its source: a few radii, a few metres at least.)
    for (const auto &e : frame.explosions)
      if (e.age < 2.5 && seen(e.position, std::max(e.radius * 3, 3 / metres)))
        return false;
    for (const auto &g : frame.groups) {
      if (g.idle > 1)
        continue;
      float centre[3], extent = 0;
      for (int k = 0; k < 3; ++k) {
        centre[k] = (g.min[k] + g.max[k]) * .5f;
        extent = std::max(extent, (g.max[k] - g.min[k]) * .5f);
      }
      if (seen(centre, extent + 2 / metres))
        return false;
    }
    // A source of no group: nothing tells how long it has been there.
    return std::none_of(frame.sources.begin(), frame.sources.end(), [&](const scene::VolumeSource &v) {
      return !v.group && seen(v.position, v.radius + 2 / metres);
    });
  }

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

  std::vector<uint32_t> flowBrickRecords(const uint32_t *data, size_t words, float contrast, float glowMaximum) {
    int complete = 0;
    const uint32_t count = NvFlowBricks_count(data, words, &complete);
    std::vector<uint32_t> out(NV_FLOW_BRICK_RECORD_HEADER_WORDS + size_t(count) * NV_FLOW_BRICK_RECORD_WORDS);
    out[0] = complete ? count : count + 1;
    out[1] = count;
    std::array<float, 256> curve;
    for (int i = 0; i < 256; ++i)
      curve[i] = std::pow(float(i) / 255.f, std::max(contrast, .01f));
    for (uint32_t i = 0; i < count; ++i) {
      const uint32_t *brick = data + NV_FLOW_BRICK_HEADER_WORDS + size_t(i) * NV_FLOW_BRICK_STRIDE_WORDS;
      uint32_t *record = &out[NV_FLOW_BRICK_RECORD_HEADER_WORDS + size_t(i) * NV_FLOW_BRICK_RECORD_WORDS];
      std::copy_n(brick, 4, record);
      const auto whole = NvFlowBricks_get(data, i);
      const float scale = whole.maxTemperature / std::max(glowMaximum, 1e-6f) * 15.f;
      uint32_t bins[NV_FLOW_BRICK_RECORD_BINS] = {};
      for (uint32_t n = 0; n < NV_FLOW_BRICK_CELLS; ++n) {
        const float x = std::min(curve[(whole.cells[n] >> 10) & 255u] * scale, 15.f);
        const uint32_t bin = std::min(uint32_t(x), 14u), upper = uint32_t((x - float(bin)) * 64.f + .5f);
        bins[bin] += 64 - upper, bins[bin + 1] += upper;
        const uint32_t root = whole.cells[n] & 1023u;
        record[12] += (root * root + 511) / 1023;
      }
      for (uint32_t b = 0; b < NV_FLOW_BRICK_RECORD_BINS; ++b)
        record[4 + b / 2] |= bins[b] << (b % 2 * 16);
    }
    return out;
  }

  bool buildFlowVolume(const uint32_t *data, size_t words, float cellSize, const FlowVolumeLimits &limits,
                       scene::FlowVolume &volume) {
    volume = {};
    int complete = 0;
    const uint32_t count = NvFlowBrickRecords_count(data, words, nullptr, &complete);
    if (!complete)
      return false;
    if (count == 0)
      return true;
    std::vector<NvFlowBrickRecord> bricks(count);
    std::unordered_map<uint64_t, uint32_t> slot;
    slot.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
      bricks[i] = NvFlowBrickRecords_get(data, i);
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
    const auto table = scene::flowEmissionTable(limits.emission);
    const float contrast = std::max(limits.temperatureContrast, .01f);
    const float metres = cellSize * limits.metersPerUnit, cellVolume = metres * metres * metres;
    for (const auto &cluster : clusters) {
      if (cluster.volume() > limits.maxBoxBricks)
        continue;
      scene::FlowVolumeBox box;
      box.contrast = contrast;
      box.offset = uint32_t(volume.cells.size()) + scene::flowMapPrefix;
      for (int a = 0; a < 3; ++a) {
        box.dims[a] = uint32_t(cluster.hi[a] - cluster.lo[a] + 1);
        box.min[a] = float(cluster.lo[a] * 8) * cellSize;
        box.max[a] = float((cluster.hi[a] + 1) * 8) * cellSize;
      }
      volume.cells.resize(box.offset + cluster.volume(), scene::flowBrickFar);
      double weight = 0, centre[3] = {}, spread = 0, power[3] = {}, smoke = 0;
      uint64_t held = 0;
      for (uint32_t index = 0; index < count; ++index) {
        const auto &brick = bricks[index];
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
        map(p[0], p[1], p[2]) = scene::flowBrickFirst + index;
        smoke += brick.smoke;
        if (brick.maxTemperature <= limits.emission.ignition)
          continue;
        // Its light, from how many of its cells are how hot, as if from its middle.
        float light[3] = {};
        for (uint32_t bin = 1; bin < NV_FLOW_BRICK_RECORD_BINS; ++bin)
          for (int a = 0; a < 3; ++a)
            light[a] += NvFlowBrickRecord_bin(&brick, bin) * table[bin][a] * cellVolume;
        const double w = light[0] * .2126 + light[1] * .7152 + light[2] * .0722;
        weight += w;
        for (int a = 0; a < 3; ++a) {
          const double q = (at[a] * 8 + 4.) * cellSize;
          centre[a] += w * q;
          spread += w * (q * q + 5.25 * cellSize * cellSize);
          power[a] += light[a];
        }
      }
      box.meanSmoke = float(smoke / double(std::max<uint64_t>(held, 1)));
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
