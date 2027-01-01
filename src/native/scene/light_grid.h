#pragma once
#include "scene/light_bvh.h"

namespace remix::scene {
  // Leaves of the light hierarchy sorted into world cells of three sizes, and
  // all of them in one list: what fills the cells' lamp lists (regir.glsl)
  // without walking the hierarchy. A cell's candidates come from the cells
  // around it at each size and from the whole list, by power; the chance of
  // each is known exactly, whichever list it came from. Built in one pass over
  // the leaves, no sorting by space and no levels to refit.
  class LightGrid {
  public:
    static constexpr uint32_t levels = 3, probes = 16;
    static constexpr float cellMeters[levels] = {8, 32, 128};
    // Words read by regir.glsl: header (4 x 4), cell table (8 each), items.
    // header[0]: table entries (a power of two), first item word, items of the
    // whole list, its power. header[1 + level][0]: cells per world unit;
    // header[1][1]: the hierarchy's nodes.
    struct Cell {
      int32_t x = 0, y = 0, z = 0;
      uint32_t key = 0; // 0: empty
      uint32_t first = 0, count = 0;
      float power = 0;
      uint32_t level = 0;
    };
    struct Item {
      uint32_t node = 0;
      float share = 0; // running share of the list's power, through this one
    };
    static_assert(sizeof(Cell) == 32 && sizeof(Item) == 8);
    static constexpr uint32_t headerWords = 16;
    static uint32_t key(int32_t x, int32_t y, int32_t z, uint32_t level);
    // False when no leaf is lit (nothing to sample).
    bool build(std::span<const LightNode> nodes, float unitsPerMeter);
    const std::vector<uint32_t> &words() const { return m_words; }

  private:
    std::vector<uint32_t> m_words;
  };
} // namespace remix::scene
