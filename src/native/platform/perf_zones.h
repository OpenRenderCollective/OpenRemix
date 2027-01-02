#pragma once
#include "platform/watch.h"
#include <array>
#include <cstdint>
#include <memory>
#include <vector>

// The named parts of a frame's work on the two threads that make it: the
// host's (its calls into OpenRemix and Present) and the one that renders.
// One Zone object at each place; zones inside each other nest. count() says
// how much there was to do. The performance log (perf_parts.h) makes sentences
// of it.
//
// While the log is on, a zone costs two readings of the processor's counter and
// a few steps in memory that is the thread's own; no locks, no allocation. Off,
// or on any other thread, it is one look at a pointer. Header-only, so that a library with such a
// place needs nothing else of the log.
//
// Names are literals: they are told apart by their address and kept as such.
namespace remix::perf {
  // What a thread recorded for a frame.
  struct ZoneTimes {
    static constexpr uint16_t none = UINT16_MAX;
    struct Zone {
      const char *name = nullptr;
      uint16_t parent = none; // an earlier one of these, or none
      uint32_t calls = 0;
      uint64_t ticks = 0; // with the zones inside it
    };
    struct Count {
      const char *name = nullptr;
      uint64_t value = 0;
    };
    std::vector<Zone> zones;
    std::vector<Count> counts;
    uint32_t dropped = 0; // zones and counts there was no room for
  };

  class ZoneRecorder {
  public:
    static constexpr uint16_t capacity = 256, deepest = 24, countCapacity = 64;

    // The number to close it by; 0: not recorded.
    uint32_t open(const char *name, uint64_t now) {
      const uint16_t parent = m_depth ? m_open[m_depth - 1].node : 0;
      uint16_t node = m_nodes[parent].firstChild, last = 0;
      while (node && m_nodes[node].name != name)
        last = node, node = m_nodes[node].next;
      if (m_depth == deepest || (!node && m_used == capacity)) {
        ++m_dropped;
        return 0;
      }
      if (!node) {
        node = m_used++;
        m_nodes[node] = {.name = name, .parent = parent};
        (last ? m_nodes[last].next : m_nodes[parent].firstChild) = node;
      }
      ++m_nodes[node].calls;
      if (!++m_serial)
        ++m_serial;
      m_open[m_depth++] = {now, m_serial, node};
      return m_serial;
    }
    // With whatever is still open inside it. One that is closed already, by
    // the zone around it, is left alone.
    void close(uint32_t serial, uint64_t now) {
      uint16_t at = m_depth;
      while (at && m_open[at - 1].serial != serial)
        --at;
      if (at)
        closeDownTo(at - 1, now);
    }
    void count(const char *name, uint64_t value) {
      for (uint16_t i = 0; i < m_countsUsed; ++i)
        if (m_counts[i].name == name) {
          m_counts[i].value += value;
          return;
        }
      if (m_countsUsed == countCapacity)
        ++m_dropped;
      else
        m_counts[m_countsUsed++] = {name, value};
    }
    // What there is since the last time, and starts again.
    std::shared_ptr<const ZoneTimes> take() {
      closeDownTo(0, ticks());
      auto out = std::make_shared<ZoneTimes>();
      out->zones.reserve(m_used);
      std::array<uint16_t, capacity> places;
      places[0] = ZoneTimes::none;
      // A node is made after the one around it, and has calls only when that has.
      for (uint16_t i = 1; i < m_used; ++i) {
        auto &node = m_nodes[i];
        if (!node.calls)
          continue;
        places[i] = uint16_t(out->zones.size());
        out->zones.push_back({node.name, places[node.parent], node.calls, node.ticks});
        node.calls = 0;
        node.ticks = 0;
      }
      out->counts.assign(m_counts.begin(), m_counts.begin() + m_countsUsed);
      out->dropped = m_dropped;
      m_countsUsed = 0;
      // Full: names that no longer come make room.
      if (m_used == capacity) {
        m_used = 1;
        m_nodes[0] = {};
      }
      m_dropped = 0;
      return out;
    }

  private:
    struct Node {
      const char *name = nullptr;
      uint16_t parent = 0, firstChild = 0, next = 0; // 0: none (it is the root)
      uint32_t calls = 0;
      uint64_t ticks = 0;
    };
    struct Open {
      uint64_t since = 0;
      uint32_t serial = 0;
      uint16_t node = 0;
    };
    void closeDownTo(uint16_t depth, uint64_t now) {
      while (m_depth > depth) {
        const auto &open = m_open[--m_depth];
        m_nodes[open.node].ticks += now - open.since;
      }
    }
    std::array<Node, capacity> m_nodes{};
    std::array<Open, deepest> m_open{};
    std::array<ZoneTimes::Count, countCapacity> m_counts{};
    uint32_t m_serial = 0, m_dropped = 0;
    uint16_t m_used = 1, m_depth = 0, m_countsUsed = 0;
  };
  // The calling thread's; null on all but the two that make the frame, and
  // while the log is off.
  inline constinit thread_local ZoneRecorder *zoneRecorder = nullptr;
  // By those two, as each frame begins: records from here on, or no longer.
  inline void recordZones(bool record = true) {
    if (!record)
      zoneRecorder = nullptr;
    else if (!zoneRecorder) {
      static thread_local std::unique_ptr<ZoneRecorder> mine = std::make_unique<ZoneRecorder>();
      zoneRecorder = mine.get();
      zoneRecorder->take(); // (of the time before the log was switched off)
    }
  }
  inline std::shared_ptr<const ZoneTimes> takeZones() { return zoneRecorder ? zoneRecorder->take() : nullptr; }

  class Zone {
  public:
    explicit Zone(const char *name) : m_recorder(zoneRecorder) {
      if (m_recorder)
        m_serial = m_recorder->open(name, ticks());
    }
    // From a moment that was read already.
    Zone(const char *name, uint64_t now) : m_recorder(zoneRecorder) {
      if (m_recorder)
        m_serial = m_recorder->open(name, now);
    }
    ~Zone() { close(); }
    Zone(const Zone &) = delete;
    Zone &operator=(const Zone &) = delete;
    // The part ends here and the next one begins, for a single reading.
    void next(const char *name) {
      if (!m_recorder)
        return;
      const uint64_t now = ticks();
      if (m_serial)
        m_recorder->close(m_serial, now);
      m_serial = m_recorder->open(name, now);
    }
    void close() {
      if (m_serial)
        m_recorder->close(m_serial, ticks());
      m_serial = 0;
    }
    void close(uint64_t now) {
      if (m_serial)
        m_recorder->close(m_serial, now);
      m_serial = 0;
    }

  private:
    ZoneRecorder *m_recorder;
    uint32_t m_serial = 0;
  };
  // A long part, one that a hang may be found in: also the thread's last step
  // for the watchdog.
  class Stage : public Zone {
  public:
    explicit Stage(const char *name) : Zone(name) { watch::step(name); }
    void next(const char *name) {
      Zone::next(name);
      watch::step(name);
    }
  };
  // How much there was to do in this frame, by a name of its own.
  inline void count(const char *name, uint64_t value = 1) {
    if (zoneRecorder)
      zoneRecorder->count(name, value);
  }
} // namespace remix::perf
