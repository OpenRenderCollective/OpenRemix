#include "physics/flow_volume.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <mutex>
#include <numeric>
#include <thread>
#include <unordered_map>

#define PNANOVDB_C
#include <PNanoVDB.h>

namespace remix::physics {
  namespace {
    // A few threads for the volume's per-cell loops: a large cloud is half a
    // million cells and more, and its volume should keep up with every
    // simulation step. The builds of two simulations (each on its builder
    // thread, which joins in) take turns loop by loop. Never destroyed: its threads wait until the
    // process ends (joining them as a library unloads could deadlock).
    class CellPool {
    public:
      static CellPool &get() {
        static CellPool *pool = new CellPool;
        return *pool;
      }
      // f(begin, end) over [0, n), in chunks, on the pool and the caller.
      void run(size_t n, const std::function<void(size_t, size_t)> &f) {
        if (n < 4096 || m_threads.empty()) {
          f(0, n);
          return;
        }
        std::lock_guard turn(m_turn);
        const size_t parts = (m_threads.size() + 1) * 4;
        {
          std::lock_guard guard(m_lock);
          m_task = &f;
          m_n = n;
          m_chunk = std::max<size_t>(1024, (n + parts - 1) / parts);
          m_next = 0;
          m_pending = m_threads.size();
          ++m_generation;
        }
        m_wake.notify_all();
        work();
        std::unique_lock guard(m_lock);
        m_done.wait(guard, [&] { return m_pending == 0; });
        m_task = nullptr;
      }

    private:
      CellPool() {
        const unsigned threads = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 8u) - 1;
        for (unsigned i = 0; i < threads; ++i)
          m_threads.emplace_back([this] { loop(); });
      }
      void work() {
        for (;;) {
          const size_t begin = m_next.fetch_add(m_chunk);
          if (begin >= m_n)
            return;
          (*m_task)(begin, std::min(m_n, begin + m_chunk));
        }
      }
      void loop() {
        uint64_t seen = 0;
        std::unique_lock guard(m_lock);
        for (;;) {
          m_wake.wait(guard, [&] { return m_generation != seen; });
          seen = m_generation;
          guard.unlock();
          work();
          guard.lock();
          if (--m_pending == 0)
            m_done.notify_one();
        }
      }
      std::vector<std::thread> m_threads;
      std::mutex m_turn; // one loop at a time
      std::mutex m_lock;
      std::condition_variable m_wake, m_done;
      const std::function<void(size_t, size_t)> *m_task = nullptr;
      size_t m_n = 0, m_chunk = 1;
      std::atomic<size_t> m_next{0};
      size_t m_pending = 0;
      uint64_t m_generation = 0;
    };
    void parallel(size_t n, const std::function<void(size_t, size_t)> &f) { CellPool::get().run(n, f); }

    uint64_t leafKey(int32_t x, int32_t y, int32_t z) {
      // 21 bits a coordinate (leaf coordinates, the index's / 8).
      return (uint64_t(uint32_t(x) & 0x1fffff) << 42) | (uint64_t(uint32_t(y) & 0x1fffff) << 21) |
             uint64_t(uint32_t(z) & 0x1fffff);
    }

    struct Cluster {
      int32_t lo[3], hi[3]; // leaf coordinates, inclusive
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

  uint16_t toHalf(float value) {
    uint32_t bits;
    std::memcpy(&bits, &value, 4);
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int32_t exponent = int32_t((bits >> 23) & 0xff) - 127 + 15;
    uint32_t mantissa = bits & 0x7fffffu;
    if (((bits >> 23) & 0xff) == 0xff)
      return uint16_t(sign | 0x7c00u | (mantissa ? 0x200u : 0u));
    if (exponent >= 31)
      return uint16_t(sign | 0x7bffu); // the largest finite half
    if (exponent <= 0) {
      if (exponent < -10)
        return uint16_t(sign);
      mantissa |= 0x800000u;
      const uint32_t shift = uint32_t(14 - exponent);
      uint32_t half = mantissa >> shift;
      if ((mantissa >> (shift - 1)) & 1u)
        ++half;
      return uint16_t(sign | half);
    }
    uint32_t half = sign | (uint32_t(exponent) << 10) | (mantissa >> 13);
    if (mantissa & 0x1000u)
      ++half; // round half up (carries into the exponent correctly)
    return uint16_t(half);
  }

  float fromHalf(uint16_t value) {
    const uint32_t sign = uint32_t(value & 0x8000u) << 16;
    uint32_t exponent = (value >> 10) & 0x1fu, mantissa = value & 0x3ffu, bits;
    if (exponent == 0) {
      if (mantissa == 0)
        bits = sign;
      else {
        exponent = 127 - 15 + 1;
        while (!(mantissa & 0x400u))
          mantissa <<= 1, --exponent;
        bits = sign | (exponent << 23) | ((mantissa & 0x3ffu) << 13);
      }
    } else if (exponent == 31)
      bits = sign | 0x7f800000u | (mantissa << 13);
    else
      bits = sign | ((exponent + 127 - 15) << 23) | (mantissa << 13);
    float out;
    std::memcpy(&out, &bits, 4);
    return out;
  }

  bool decodeNanoVdb(const uint8_t *data, size_t size, bool temperature, float unitsPerWorld, FlowLeaves &out) {
    if (!data || size < PNANOVDB_GRID_SIZE + PNANOVDB_TREE_SIZE || (reinterpret_cast<uintptr_t>(data) & 3))
      return false;
    pnanovdb_buf_t buf = pnanovdb_make_buf(reinterpret_cast<uint32_t *>(const_cast<uint8_t *>(data)), size / 4);
    pnanovdb_grid_handle_t grid = {pnanovdb_address_null()};
    if (pnanovdb_grid_get_magic(buf, grid) != PNANOVDB_MAGIC_NUMBER &&
        pnanovdb_grid_get_magic(buf, grid) != PNANOVDB_MAGIC_GRID)
      return false;
    const pnanovdb_grid_type_t type = pnanovdb_grid_get_grid_type(buf, grid);
    if (type != PNANOVDB_GRID_TYPE_FLOAT && type != PNANOVDB_GRID_TYPE_HALF)
      return false;
    const pnanovdb_tree_handle_t tree = pnanovdb_grid_get_tree(buf, grid);
    const uint32_t count = pnanovdb_tree_get_node_count_leaf(buf, tree);
    const uint64_t first = pnanovdb_tree_get_node_offset_leaf(buf, tree);
    const uint32_t leafSize = PNANOVDB_GRID_TYPE_GET(type, leaf_size);
    if (count && (first == 0 || tree.address.byte_offset + first + uint64_t(count) * leafSize > size))
      return false;
    // Index space to world: the map's scale and translation (Flow's grids are axis aligned).
    const pnanovdb_map_handle_t map = pnanovdb_grid_get_map(buf, grid);
    pnanovdb_vec3_t zero = {0, 0, 0}, one = {1, 1, 1};
    const pnanovdb_vec3_t a = pnanovdb_map_apply(buf, map, &zero), b = pnanovdb_map_apply(buf, map, &one);
    const float scale = 1.f / std::max(unitsPerWorld, 1e-12f);
    out.cellSize = (b.x - a.x) * scale;
    // NanoVDB's index ijk is a voxel's centre; FlowLeaves keeps its corner.
    out.offset[0] = a.x * scale - .5f * out.cellSize;
    out.offset[1] = a.y * scale - .5f * out.cellSize;
    out.offset[2] = a.z * scale - .5f * out.cellSize;
    std::unordered_map<uint64_t, uint32_t> index;
    index.reserve(out.leaves.size() + count);
    for (uint32_t i = 0; i < out.leaves.size(); ++i) {
      const auto &l = out.leaves[i];
      index.emplace(leafKey(l.origin[0] >> 3, l.origin[1] >> 3, l.origin[2] >> 3), i);
    }
    for (uint32_t i = 0; i < count; ++i) {
      pnanovdb_leaf_handle_t leaf = {pnanovdb_address_offset64(tree.address, first + uint64_t(i) * leafSize)};
      const pnanovdb_coord_t origin = pnanovdb_leaf_get_bbox_min(buf, leaf);
      const int32_t o[3] = {origin.x & ~7, origin.y & ~7, origin.z & ~7};
      const auto [it, added] = index.emplace(leafKey(o[0] >> 3, o[1] >> 3, o[2] >> 3), uint32_t(out.leaves.size()));
      if (added) {
        out.leaves.emplace_back();
        std::copy(o, o + 3, out.leaves.back().origin);
      }
      float *values = temperature ? out.leaves[it->second].temperature : out.leaves[it->second].smoke;
      for (uint32_t n = 0; n < 512; ++n) {
        if (!pnanovdb_leaf_get_value_mask(buf, leaf, n))
          continue;
        const pnanovdb_address_t address = pnanovdb_leaf_get_table_address(type, buf, leaf, n);
        values[n] = type == PNANOVDB_GRID_TYPE_FLOAT ? pnanovdb_read_float(buf, address)
                                                     : fromHalf(uint16_t(pnanovdb_read_half(buf, address)));
      }
    }
    return true;
  }

  scene::FlowVolume buildFlowVolume(const FlowLeaves &input, const FlowVolumeLimits &limits) {
    scene::FlowVolume volume;
    const auto &leaves = input.leaves;
    // The leaves holding anything to see, grouped where they touch.
    std::vector<uint32_t> active;
    for (uint32_t i = 0; i < leaves.size(); ++i) {
      const auto &l = leaves[i];
      for (uint32_t n = 0; n < 512; ++n)
        if (l.smoke[n] > limits.smokeThreshold ||
            l.temperature[n] * limits.temperatureScale > limits.temperatureThreshold) {
          active.push_back(i);
          break;
        }
    }
    if (active.empty())
      return volume;
    std::unordered_map<uint64_t, uint32_t> slot;
    slot.reserve(active.size());
    for (uint32_t k = 0; k < active.size(); ++k) {
      const auto &o = leaves[active[k]].origin;
      slot.emplace(leafKey(o[0] >> 3, o[1] >> 3, o[2] >> 3), k);
    }
    std::vector<uint32_t> parent(active.size());
    std::iota(parent.begin(), parent.end(), 0u);
    for (uint32_t k = 0; k < active.size(); ++k) {
      const auto &o = leaves[active[k]].origin;
      for (int dx = -1; dx <= 1; ++dx)
        for (int dy = -1; dy <= 1; ++dy)
          for (int dz = -1; dz <= 1; ++dz) {
            const auto it = slot.find(leafKey((o[0] >> 3) + dx, (o[1] >> 3) + dy, (o[2] >> 3) + dz));
            if (it != slot.end()) {
              const uint32_t a = findRoot(parent, k), b = findRoot(parent, it->second);
              if (a != b)
                parent[std::max(a, b)] = std::min(a, b);
            }
          }
    }
    std::unordered_map<uint32_t, Cluster> byRoot;
    for (uint32_t k = 0; k < active.size(); ++k) {
      const auto &o = leaves[active[k]].origin;
      const int32_t c[3] = {o[0] >> 3, o[1] >> 3, o[2] >> 3};
      const auto [it, added] = byRoot.try_emplace(findRoot(parent, k), Cluster{{c[0], c[1], c[2]}, {c[0], c[1], c[2]}});
      if (!added)
        for (int a = 0; a < 3; ++a)
          it->second.lo[a] = std::min(it->second.lo[a], c[a]), it->second.hi[a] = std::max(it->second.hi[a], c[a]);
    }
    std::vector<Cluster> clusters;
    for (auto &[root, cluster] : byRoot)
      clusters.push_back(cluster);
    // Boxes must not overlap (the tracer would count a cell twice): those
    // that do, and the cheapest pairs past the slots, become one.
    for (bool merging = true; merging;) {
      merging = false;
      for (size_t i = 0; i < clusters.size() && !merging; ++i)
        for (size_t j = i + 1; j < clusters.size() && !merging; ++j)
          if (clusters[i].touches(clusters[j])) {
            clusters[i] = clusters[i].merged(clusters[j]);
            clusters.erase(clusters.begin() + j);
            merging = true;
          }
      if (!merging && clusters.size() > std::clamp(limits.maxBoxes, 1u, scene::flowVolumeSlots)) {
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
    const float cell = input.cellSize;
    for (const auto &cluster : clusters) {
      int32_t lo[3];
      uint32_t span[3];
      for (int a = 0; a < 3; ++a)
        lo[a] = cluster.lo[a] * 8, span[a] = uint32_t(cluster.hi[a] - cluster.lo[a] + 1) * 8;
      // Coarsened by 2 until the box fits its cells.
      uint32_t factor = 1;
      auto cellsAt = [&](uint32_t f) {
        return uint64_t((span[0] + f - 1) / f) * ((span[1] + f - 1) / f) * ((span[2] + f - 1) / f);
      };
      while (cellsAt(factor) > std::max(limits.maxCells, 1u) && factor < 64)
        factor *= 2;
      scene::FlowVolumeBox box;
      for (int a = 0; a < 3; ++a) {
        box.dims[a] = (span[a] + factor - 1) / factor;
        box.min[a] = float(lo[a]) * cell + input.offset[a];
        box.max[a] = float(lo[a] + int32_t(box.dims[a] * factor)) * cell + input.offset[a];
      }
      const size_t cells = size_t(box.dims[0]) * box.dims[1] * box.dims[2];
      std::vector<float> smoke(cells), temperature(cells);
      auto add = [&](const FlowLeaf &l) {
        bool inside = true;
        for (int a = 0; a < 3; ++a)
          inside &= l.origin[a] >= lo[a] && l.origin[a] < lo[a] + int32_t(span[a]);
        if (!inside)
          return;
        for (uint32_t n = 0; n < 512; ++n) {
          const uint32_t x = uint32_t(l.origin[0] - lo[0]) + (n >> 6),
                         y = uint32_t(l.origin[1] - lo[1]) + ((n >> 3) & 7),
                         z = uint32_t(l.origin[2] - lo[2]) + (n & 7);
          const size_t at = (size_t(z / factor) * box.dims[1] + y / factor) * box.dims[0] + x / factor;
          smoke[at] += l.smoke[n];
          temperature[at] += l.temperature[n];
        }
      };
      // At full resolution each leaf has cells of its own: in parallel.
      // Coarsened, leaves share cells.
      if (factor == 1)
        parallel(leaves.size() * 64, [&](size_t begin, size_t end) {
          for (size_t i = (begin + 63) / 64; i < (end + 63) / 64 && i < leaves.size(); ++i)
            add(leaves[i]);
        });
      else
        for (const auto &l : leaves)
          add(l);
      // Cells a leaf left out (empty space) count as empty: the average is over the whole coarse cell.
      const float share = 1.f / float(factor * factor * factor);
      box.offset = uint32_t(volume.cells.size() / scene::flowCellWords);
      volume.cells.resize(volume.cells.size() + cells * scene::flowCellWords);
      scene::FlowVolume::Glow glow;
      const float cellWorld = cell * float(factor);
      const float cellMeters = cellWorld * limits.metersPerUnit;
      const float cellVolume = cellMeters * cellMeters * cellMeters;
      double weight = 0, centre[3] = {}, spread = 0, power[3] = {};
      std::mutex sums;
      parallel(cells, [&](size_t begin, size_t end) {
        double w0 = 0, c0[3] = {}, s0 = 0, p0[3] = {};
        for (size_t at = begin; at < end; ++at) {
          const float s = factor > 1 ? smoke[at] * share : smoke[at];
          float t = factor > 1 ? temperature[at] * share : temperature[at];
          if (limits.temperatureContrast != 1)
            t = std::pow(std::max(t, 0.f), limits.temperatureContrast);
          t *= limits.temperatureScale;
          volume.cells[(size_t(box.offset) + at) * scene::flowCellWords] =
              uint32_t(toHalf(std::max(s, 0.f))) | (uint32_t(toHalf(std::max(t, 0.f))) << 16);
          if (t <= limits.emission.ignition)
            continue;
          const auto e = scene::flowEmissionAt(table, limits.emission.temperatureMax, t);
          const double w = (e[0] * .2126 + e[1] * .7152 + e[2] * .0722) * cellVolume;
          const uint32_t x = uint32_t(at % box.dims[0]), y = uint32_t((at / box.dims[0]) % box.dims[1]),
                         z = uint32_t(at / (size_t(box.dims[0]) * box.dims[1]));
          const double p[3] = {box.min[0] + (x + .5) * cellWorld, box.min[1] + (y + .5) * cellWorld,
                               box.min[2] + (z + .5) * cellWorld};
          w0 += w;
          for (int a = 0; a < 3; ++a) {
            c0[a] += w * p[a];
            p0[a] += e[a] * cellVolume;
          }
          s0 += w * (p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
        }
        std::lock_guard guard(sums);
        weight += w0, spread += s0;
        for (int a = 0; a < 3; ++a)
          centre[a] += c0[a], power[a] += p0[a];
      });
      if (weight > 0) {
        double c2 = 0;
        for (int a = 0; a < 3; ++a) {
          glow.centre[a] = float(centre[a] / weight);
          c2 += double(glow.centre[a]) * glow.centre[a];
          glow.power[a] = float(power[a]);
        }
        glow.radius = float(std::sqrt(std::max(spread / weight - c2, 0.0)));
      }
      volume.boxes.push_back(box);
      volume.glows.push_back(glow);
    }
    lightFlowVolume(volume, limits);
    return volume;
  }

  std::shared_ptr<const scene::FlowVolume> joinFlowVolumes(const std::shared_ptr<const scene::FlowVolume> &a,
                                                           const std::shared_ptr<const scene::FlowVolume> &b) {
    if (!a || !b)
      return a ? a : b;
    auto out = std::make_shared<scene::FlowVolume>(*a);
    const uint32_t first = uint32_t(out->cells.size() / scene::flowCellWords);
    out->cells.insert(out->cells.end(), b->cells.begin(), b->cells.end());
    for (size_t i = 0; i < b->boxes.size() && out->boxes.size() < scene::flowVolumeSlots; ++i) {
      out->boxes.push_back(b->boxes[i]);
      out->boxes.back().offset += first;
      out->glows.push_back(b->glows[i]);
    }
    return out;
  }

  std::vector<float> sweepDepth(const std::vector<float> &density, const uint32_t dims[3], const float toLight[3]) {
    // Slices across the axis the light comes most along, from its side: a
    // cell's depth is its own and that of the cell one slice towards the
    // light (bilinear in that slice, nothing past the box's sides).
    const size_t n[3] = {dims[0], dims[1], dims[2]};
    std::vector<float> depth(density.size(), 0.f);
    int a = 0;
    for (int k = 1; k < 3; ++k)
      if (std::abs(toLight[k]) > std::abs(toLight[a]))
        a = k;
    const int b = (a + 1) % 3, c = (a + 2) % 3;
    const float along = std::max(std::abs(toLight[a]), 1e-6f);
    const float db = toLight[b] / along, dc = toLight[c] / along;
    const float step = 1 / along; // cells of path a slice
    const bool fromHigh = toLight[a] > 0;
    auto index = [&](size_t i[3]) { return (i[2] * n[1] + i[1]) * n[0] + i[0]; };
    for (size_t k = 0; k < n[a]; ++k) {
      const size_t slice = fromHigh ? n[a] - 1 - k : k;
      // A slice's cells depend only on the slice before: in parallel within it.
      parallel(n[b] * n[c], [&](size_t begin, size_t end) {
        for (size_t q = begin; q < end; ++q) {
          const size_t i = q % n[b], j = q / n[b];
          size_t at[3];
          at[a] = slice, at[b] = i, at[c] = j;
          const size_t here = index(at);
          float previous = 0;
          if (k > 0) {
            const float pb = float(i) + db, pc = float(j) + dc;
            const float fb = std::floor(pb), fc = std::floor(pc);
            const float wb = pb - fb, wc = pc - fc;
            size_t from[3];
            from[a] = fromHigh ? slice + 1 : slice - 1;
            for (int corner = 0; corner < 4; ++corner) {
              const int64_t ib = int64_t(fb) + (corner & 1), ic = int64_t(fc) + (corner >> 1);
              if (ib < 0 || ic < 0 || ib >= int64_t(n[b]) || ic >= int64_t(n[c]))
                continue;
              from[b] = size_t(ib), from[c] = size_t(ic);
              const float w = (corner & 1 ? wb : 1 - wb) * (corner >> 1 ? wc : 1 - wc);
              previous += depth[index(from)] * w;
            }
          }
          depth[here] = previous + density[here] * step;
        }
      });
    }
    return depth;
  }

  void lightFlowVolume(scene::FlowVolume &volume, const FlowVolumeLimits &limits) {
    const float up[3] = {limits.upAxis == 0 ? 1.f : 0.f, limits.upAxis == 1 ? 1.f : 0.f,
                         limits.upAxis >= 2 ? 1.f : 0.f};
    for (size_t bi = 0; bi < volume.boxes.size(); ++bi) {
      auto &box = volume.boxes[bi];
      const size_t cells = size_t(box.dims[0]) * box.dims[1] * box.dims[2];
      std::vector<float> smoke(cells);
      double total = 0;
      std::mutex sums;
      parallel(cells, [&](size_t begin, size_t end) {
        double part = 0;
        for (size_t at = begin; at < end; ++at) {
          smoke[at] = fromHalf(uint16_t(volume.cells[(box.offset + at) * scene::flowCellWords] & 0xffff));
          part += smoke[at];
        }
        std::lock_guard guard(sums);
        total += part;
      });
      // Extinction per cell at density 1.
      const float cellMeters = (box.max[0] - box.min[0]) / float(std::max(box.dims[0], 1u)) * limits.metersPerUnit;
      const float sigmaCell = limits.smokeDensity * cellMeters;
      const auto sun = sweepDepth(smoke, box.dims, limits.toSun);
      const auto sky = sweepDepth(smoke, box.dims, up);
      // The fire's light: its power from its centre, falling off by the
      // inverse square (no nearer than its spread), dimmed by the box's mean
      // smoke over the way.
      const auto &glow = volume.glows[bi];
      const bool fire = glow.power[0] + glow.power[1] + glow.power[2] > 0;
      const float mean = float(total / double(std::max<size_t>(cells, 1)));
      std::vector<float> fireLight(fire ? cells : 0);
      float fireMax = 0;
      if (fire) {
        const float cellWorld = cellMeters / std::max(limits.metersPerUnit, 1e-9f);
        const float spread = std::max(glow.radius, cellWorld) * limits.metersPerUnit;
        parallel(cells, [&](size_t begin, size_t end) {
          float most = 0;
          for (size_t at = begin; at < end; ++at) {
            if (smoke[at] <= 0)
              continue; // lit only where there is smoke to see it
            const uint32_t x = uint32_t(at % box.dims[0]), y = uint32_t((at / box.dims[0]) % box.dims[1]),
                           z = uint32_t(at / (size_t(box.dims[0]) * box.dims[1]));
            const float p[3] = {box.min[0] + (x + .5f) * cellWorld, box.min[1] + (y + .5f) * cellWorld,
                                box.min[2] + (z + .5f) * cellWorld};
            float d2 = 0;
            for (int k = 0; k < 3; ++k)
              d2 += (p[k] - glow.centre[k]) * (p[k] - glow.centre[k]);
            const float d = std::sqrt(d2) * limits.metersPerUnit;
            const float reach = std::max(d, spread);
            fireLight[at] =
                std::exp(-limits.smokeDensity * mean * std::max(d - spread, 0.f)) / (12.566371f * reach * reach);
            most = std::max(most, fireLight[at]);
          }
          std::lock_guard guard(sums);
          fireMax = std::max(fireMax, most);
        });
      }
      box.fireScale = fireMax;
      parallel(cells, [&](size_t begin, size_t end) {
        for (size_t at = begin; at < end; ++at) {
          if (smoke[at] <= 0)
            continue; // no smoke: no light to keep (the word stays 0)
          const float sunT = std::exp(-sigmaCell * std::max(sun[at] - smoke[at] * .5f, 0.f));
          const float skyT = std::exp(-sigmaCell * std::max(sky[at] - smoke[at] * .5f, 0.f));
          const float f = fireMax > 0 ? fireLight[at] / fireMax : 0.f;
          volume.cells[(box.offset + at) * scene::flowCellWords + 1] =
              uint32_t(std::lround(std::clamp(sunT, 0.f, 1.f) * 1023)) |
              (uint32_t(std::lround(std::clamp(skyT, 0.f, 1.f) * 1023)) << 10) |
              (uint32_t(std::lround(std::clamp(f, 0.f, 1.f) * 4095)) << 20);
        }
      });
    }
  }
} // namespace remix::physics
