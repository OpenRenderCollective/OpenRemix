#pragma once
// Where the static instances' surfaces are in the surface table, and which of
// the table's entries changed since a reader last looked. No Vulkan here.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace remix::trace {
  // Entries [first, first + count) of a table.
  struct Range {
    uint32_t first = 0, count = 0;
    bool operator==(const Range &) const = default;
  };

  // The changes of a table by version. Each reader (a frame slot's copy on the
  // card) remembers the version it holds and asks for what came after it.
  class ChangeLog {
  public:
    static constexpr size_t capacity = 32768;
    // The table was written whole: nothing before this version is known.
    void restart(uint64_t version) {
      m_entries.clear();
      m_start = version;
    }
    // Versions never go down.
    void add(uint64_t version, uint32_t first, uint32_t count) {
      if (!count)
        return;
      if (m_entries.size() >= capacity) {
        // Whole versions, the older half.
        const uint64_t last = m_entries[capacity / 2].version;
        m_entries.erase(m_entries.begin(), after(last));
        m_start = last;
      }
      if (version > m_start)
        m_entries.push_back({version, {first, count}});
    }
    // What changed after `version`, ascending and without overlaps; ranges at
    // most `gap` entries apart become one. False: not known, take all of it.
    bool since(uint64_t version, uint32_t gap, std::vector<Range> &out) const {
      out.clear();
      if (version < m_start)
        return false;
      for (auto it = after(version); it != m_entries.end(); ++it)
        out.push_back(it->range);
      std::sort(out.begin(), out.end(), [](const Range &a, const Range &b) { return a.first < b.first; });
      size_t kept = 0;
      for (const Range range : out) {
        if (kept && range.first <= out[kept - 1].first + out[kept - 1].count + gap) {
          auto &last = out[kept - 1];
          last.count = std::max(last.first + last.count, range.first + range.count) - last.first;
        } else
          out[kept++] = range;
      }
      out.resize(kept);
      return true;
    }

  private:
    struct Entry {
      uint64_t version = 0;
      Range range;
    };
    std::vector<Entry>::const_iterator after(uint64_t version) const {
      return std::upper_bound(m_entries.begin(), m_entries.end(), version,
                              [](uint64_t v, const Entry &entry) { return v < entry.version; });
    }
    std::vector<Entry> m_entries;
    uint64_t m_start = 0;
  };

  // An instance's surfaces in the table.
  struct Place {
    static constexpr uint32_t none = ~0u;
    uint32_t slot = 0;                        // of its unit
    uint32_t surface = none, surfaces = 0;    // none: it has yet to get a place
    uint32_t primaryFirst = 0, primaries = 0; // in the list of primary draws
    uint32_t end() const { return surface + surfaces; }
  };

  // Places rise in trace order, as they would without gaps: the shaders walk
  // layers at one distance in the order of their surface numbers (pathtrace.comp
  // tieScene). Instance ids are hashes, so a new instance belongs anywhere in
  // the list: free entries are spread through the table, and only the
  // neighbours up to the nearest of them move.
  namespace places {
    // Beyond this many surfaces to move for one spot, all are laid out again.
    constexpr size_t widest = 4096;

    // Lays all out; `loose` leaves a free entry for every four used. Returns
    // the table's size.
    inline size_t layOut(std::vector<Place> &places, bool loose) {
      size_t used = 0;
      for (auto &place : places) {
        place.surface = uint32_t(used + (loose ? used / 4 : 0));
        used += place.surfaces;
      }
      return used + (loose ? used / 4 : 0);
    }

    struct Moved {
      uint32_t index = 0;            // in places
      uint32_t before = Place::none; // its place until now
    };
    // Gives those without a place one (unplaced: their indices, ascending),
    // moving others where there is no room between the neighbours. The table
    // may grow at its end. False: too many would move; some places are changed
    // then, and all need laying out again.
    inline bool fit(std::vector<Place> &places, const std::vector<uint32_t> &unplaced, size_t &size,
                    std::vector<Moved> &moved) {
      const size_t count = places.size();
      for (const uint32_t index : unplaced) {
        if (places[index].surface != Place::none)
          continue; // placed with the one before it
        size_t a = index, b = index, surfaces = 0;
        const auto takeRight = [&] {
          do
            surfaces += places[b++].surfaces;
          while (b < count && places[b].surface == Place::none);
        };
        takeRight();
        size_t from = 0, to = 0;
        for (;;) {
          from = a ? places[a - 1].end() : 0;
          to = b < count ? places[b].surface : size;
          // A wide stretch keeps some room for the next ones.
          if (to - from >= surfaces + (surfaces > 64 ? surfaces / 16 : 0))
            break;
          if (b == count) {
            to = size = from + surfaces + std::max<size_t>(surfaces / 4, 64);
            break;
          }
          if (surfaces > widest)
            return false;
          // On to the side whose next gap is the larger one.
          const size_t right = (b + 1 < count && places[b + 1].surface != Place::none ? places[b + 1].surface
                                : b + 1 < count                                       ? places[b].end()
                                                                                      : size) -
                               places[b].end();
          const size_t left = a ? places[a - 1].surface - (a > 1 ? places[a - 2].end() : 0) : 0;
          if (a && left >= right)
            surfaces += places[--a].surfaces;
          else
            takeRight();
        }
        const size_t free = to - from - surfaces, units = b - a;
        size_t used = 0;
        for (size_t i = a; i < b; ++i) {
          auto &place = places[i];
          const auto at = uint32_t(from + used + free * (i - a + 1) / (units + 1));
          used += place.surfaces;
          if (place.surface == at)
            continue;
          moved.push_back({uint32_t(i), place.surface});
          place.surface = at;
        }
      }
      // (One may have moved twice, for two neighbours: its first place counts.)
      std::stable_sort(moved.begin(), moved.end(), [](const Moved &x, const Moved &y) { return x.index < y.index; });
      moved.erase(
          std::unique(moved.begin(), moved.end(), [](const Moved &x, const Moved &y) { return x.index == y.index; }),
          moved.end());
      return true;
    }
  } // namespace places
} // namespace remix::trace
