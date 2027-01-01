#include "scene/light_grid.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace remix::scene {
  namespace {
    // pathtrace.comp's hash.
    uint32_t mix(uint32_t x) {
      x ^= x >> 16;
      x *= 0x7feb352du;
      x ^= x >> 15;
      x *= 0x846ca68bu;
      return x ^ (x >> 16);
    }
    struct Leaf {
      uint32_t node;
      float power, center[3];
    };
  } // namespace

  uint32_t LightGrid::key(int32_t x, int32_t y, int32_t z, uint32_t level) {
    return std::max(1u, mix(mix(uint32_t(x) + level * 0x632be5abu) ^ mix(uint32_t(y) + 0x9e3779b9u) ^
                            mix(uint32_t(z) + 0x85ebca6bu)));
  }

  bool LightGrid::build(std::span<const LightNode> nodes, float unitsPerMeter) {
    m_words.clear();
    std::vector<Leaf> leaves;
    leaves.reserve(nodes.size() / 2 + 1);
    for (uint32_t i = 0; i < nodes.size(); ++i) {
      const auto &n = nodes[i];
      if (n.links[3] > 1 || !(n.minimumPower[3] > 0) || !std::isfinite(n.minimumPower[3]))
        continue;
      Leaf leaf{i, n.minimumPower[3], {}};
      for (int c = 0; c < 3; ++c)
        leaf.center[c] = .5f * (n.maximum[c] + n.minimumPower[c]);
      if (std::isfinite(leaf.center[0]) && std::isfinite(leaf.center[1]) && std::isfinite(leaf.center[2]))
        leaves.push_back(leaf);
    }
    if (leaves.empty())
      return false;
    const float units = unitsPerMeter > 0 && std::isfinite(unitsPerMeter) ? unitsPerMeter : 1;
    float inverse[levels];
    for (uint32_t l = 0; l < levels; ++l)
      inverse[l] = 1 / (cellMeters[l] * units);
    // Lamps mostly stand together, many to a cell: small at first. A cell that
    // finds no place within the probes makes the table larger.
    uint32_t capacity = std::bit_ceil(std::max(uint32_t(leaves.size()) / 2u, 64u));
    std::vector<Cell> cells;
    std::vector<uint32_t> places(leaves.size() * levels);
    for (bool placed = false; !placed; capacity *= 2) {
      cells.assign(capacity, {});
      placed = true;
      for (size_t i = 0; placed && i < leaves.size(); ++i)
        for (uint32_t l = 0; placed && l < levels; ++l) {
          int32_t at[3];
          for (int c = 0; c < 3; ++c)
            at[c] = int32_t(std::floor(std::clamp(leaves[i].center[c] * inverse[l], -1e9f, 1e9f)));
          const uint32_t k = key(at[0], at[1], at[2], l);
          placed = false;
          for (uint32_t p = 0; p < probes && !placed; ++p) {
            const uint32_t slot = (k + p) & (capacity - 1);
            auto &cell = cells[slot];
            if (!cell.key)
              cell = {at[0], at[1], at[2], k, 0, 0, 0, l};
            if (cell.key == k && cell.x == at[0] && cell.y == at[1] && cell.z == at[2] && cell.level == l) {
              ++cell.count;
              places[i * levels + l] = slot;
              placed = true;
            }
          }
        }
      if (placed)
        break;
    }
    // The whole list first, then each cell's.
    const uint32_t total = uint32_t(leaves.size());
    std::vector<Item> items(size_t(total) * (levels + 1));
    uint32_t next = total;
    for (auto &cell : cells)
      if (cell.key) {
        cell.first = next;
        next += cell.count;
        cell.count = 0;
      }
    std::vector<double> sums(capacity, 0.);
    double all = 0;
    for (uint32_t i = 0; i < total; ++i) {
      all += leaves[i].power;
      items[i] = {leaves[i].node, float(all)};
      for (uint32_t l = 0; l < levels; ++l) {
        const uint32_t slot = places[size_t(i) * levels + l];
        auto &cell = cells[slot];
        sums[slot] += leaves[i].power;
        items[cell.first + cell.count++] = {leaves[i].node, float(sums[slot])};
      }
    }
    const auto normalize = [&](uint32_t first, uint32_t count, float sum) {
      for (uint32_t i = 0; i < count; ++i)
        items[first + i].share = std::min(items[first + i].share / sum, 1.f);
      items[first + count - 1].share = 1;
    };
    normalize(0, total, float(all));
    for (uint32_t slot = 0; slot < capacity; ++slot)
      if (cells[slot].key) {
        cells[slot].power = float(sums[slot]);
        normalize(cells[slot].first, cells[slot].count, cells[slot].power);
      }
    const size_t cellWords = size_t(capacity) * sizeof(Cell) / 4;
    m_words.assign(headerWords + cellWords + items.size() * 2, 0);
    m_words[0] = capacity;
    m_words[1] = uint32_t(headerWords + cellWords);
    m_words[2] = total;
    m_words[3] = std::bit_cast<uint32_t>(float(all));
    m_words[5] = uint32_t(nodes.size());
    for (uint32_t l = 0; l < levels; ++l)
      m_words[4 + l * 4] = std::bit_cast<uint32_t>(inverse[l]);
    std::memcpy(m_words.data() + headerWords, cells.data(), cellWords * 4);
    std::memcpy(m_words.data() + headerWords + cellWords, items.data(), items.size() * sizeof(Item));
    return true;
  }
} // namespace remix::scene
