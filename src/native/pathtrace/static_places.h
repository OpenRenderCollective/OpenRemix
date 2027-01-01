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
    bool hidden = false; // it keeps its place, but nothing refers to it and its draws are in no list
    uint32_t end() const { return surface + surfaces; }
    uint32_t primaryEnd() const { return primaryFirst + (hidden ? 0 : primaries); }
  };

  // Places rise in trace order, as they would without gaps: the shaders walk
  // layers at one distance in the order of their surface numbers (pathtrace.comp
  // tieScene). Instance ids are hashes, so a new instance belongs anywhere in
  // the list: free entries are spread through the table, and only the
  // neighbours up to the nearest of them move.
  namespace places {
    // Beyond this many surfaces to move for one spot, all are laid out again.
    constexpr size_t widest = 4096;

    // The free entries `used` surfaces get beside them: a new stretch of a
    // world may bring as many surfaces as there are within a few frames. (With
    // a quarter of `used` the list was full after a sixth more, and all of it
    // was laid out again several times on the way.)
    inline size_t room(size_t used) { return used + std::min<size_t>(used, 6000); }

    // The size a table of `size` entries has at the most after its next step up
    // (begin(): from two thirds in use to twice what is in use, and 6000), with
    // a few thousand surfaces coming in at once: known long before, so that the
    // memory for it can be there.
    inline size_t ahead(size_t size) { return size + size / 3 + 8192; }

    // Lays all out; `loose` spreads room() through the table. Returns the
    // table's size.
    inline size_t layOut(std::vector<Place> &places, bool loose) {
      size_t used = 0;
      for (const auto &place : places)
        used += place.surfaces;
      const size_t size = used + (loose ? room(used) : 0);
      size_t before = 0;
      for (auto &place : places) {
        place.surface = uint32_t(uint64_t(before) * size / std::max<size_t>(used, 1));
        before += place.surfaces;
      }
      return size;
    }

    struct Moved {
      uint32_t index = 0;            // in places
      uint32_t before = Place::none; // its place until now
    };
    // Gives those without a place one (unplaced: their indices, ascending),
    // moving others where there is no room between the neighbours. The table
    // may grow at its end. False: too many would move; some places are changed
    // then (named in moved), and all need laying out again. settle() moved then.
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
      return true;
    }
    // One may have moved several times: its first place counts.
    inline void settle(std::vector<Moved> &moved) {
      std::stable_sort(moved.begin(), moved.end(), [](const Moved &x, const Moved &y) { return x.index < y.index; });
      moved.erase(
          std::unique(moved.begin(), moved.end(), [](const Moved &x, const Moved &y) { return x.index == y.index; }),
          moved.end());
    }

    // The free entries, brought back to an even spread a part a frame, before
    // there are too few: opening goes from the table's (new) end down, closing
    // from its start up. Between two parts anything may be put in or taken out.
    struct Sweep {
      enum class Way : uint8_t { none, open, close };
      Way way = Way::none;
      size_t front = 0; // where it has come to: a place or the table's end
    };
    // Begins one where it is time to; the table may become longer.
    inline void begin(Sweep &sweep, size_t &size, size_t used, size_t largest) {
      const size_t wanted = std::min(used + room(used), largest);
      if (sweep.way != Sweep::Way::none)
        return;
      if (size - used < room(used) / 2 && wanted > size) {
        size = wanted;
        sweep = {Sweep::Way::open, size};
      } else if (size > 2 * wanted + 1024)
        sweep = {Sweep::Way::close, 0};
    }
    // How many surfaces to move this frame: a megabyte and a half to write and
    // to copy to the card, more while many are coming in, which would else use
    // up the free entries the sweep has yet to reach.
    constexpr size_t leastPace = 2048;
    inline size_t pace(size_t added, size_t least = leastPace) { return std::max(least, added * 3); }
    // Moves about `budget` surfaces. All have places.
    inline void advance(Sweep &sweep, std::vector<Place> &places, size_t &size, size_t budget,
                        std::vector<Moved> &moved) {
      if (sweep.way == Sweep::Way::none)
        return;
      const size_t count = places.size();
      size_t k = std::lower_bound(places.begin(), places.end(), sweep.front,
                                  [](const Place &place, size_t front) { return place.surface < front; }) -
                 places.begin();
      size_t before = 0; // surfaces up to k
      for (size_t i = 0; i < k; ++i)
        before += places[i].surfaces;
      const auto put = [&](size_t i, size_t at) {
        auto &place = places[i];
        if (place.surface == at)
          return;
        moved.push_back({uint32_t(i), place.surface});
        place.surface = uint32_t(at);
        budget -= std::min<size_t>(budget, place.surfaces);
      };
      if (sweep.way == Sweep::Way::open) {
        // What is left shares the room below the front evenly.
        const uint64_t room = k < count ? places[k].surface : size, share = before;
        for (; k && budget; --k) {
          before -= places[k - 1].surfaces;
          put(k - 1, std::max<size_t>(uint64_t(before) * room / share, k > 1 ? places[k - 2].end() : 0));
        }
        if (k)
          sweep.front = places[k].surface;
        else
          sweep = {};
      } else {
        size_t used = before;
        for (size_t i = k; i < count; ++i)
          used += places[i].surfaces;
        const uint64_t wanted = used + room(used);
        for (; k < count && budget; ++k) {
          const size_t limit = (k + 1 < count ? places[k + 1].surface : size) - places[k].surfaces;
          put(k,
              std::max<size_t>(std::min<size_t>(uint64_t(before) * wanted / used, limit), k ? places[k - 1].end() : 0));
          before += places[k].surfaces;
        }
        if (k < count)
          sweep.front = places[k].surface;
        else {
          size = std::max<size_t>(wanted, count ? places.back().end() : 0);
          sweep = {};
        }
      }
    }
  } // namespace places
} // namespace remix::trace
